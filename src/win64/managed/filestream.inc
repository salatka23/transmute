// A file-backed Stream holds a scoped cursor into the guest filesystem.
// Stream aliases, BinaryReader and BinaryWriter share the same position,
// share mode and lifetime. Closing a stream releases its guest file even
// if the managed wrapper remains reachable.
    static void close_stream(StreamState& state) {
        state.open = false;
        state.file = {};
    }
    Va cursor_action(StreamState& state, StreamAction op, std::int64_t offset = 0, std::span<Byte> bytes = {}) {
        if (!state.open || !state.file) fault("System.ObjectDisposedException","closed file stream");
        progress();
        const auto reply = state.file(op,offset,bytes);
        if (reply.error) file_error(reply.error);
        if (reply.result > INT64_MAX ||
            ((op == StreamAction::Read || op == StreamAction::Write) && reply.result > bytes.size()))
            fail("invalid guest file cursor response");
        return reply.result;
    }
    Va stream_position(StreamState& state) {
        return state.file ? cursor_action(state,StreamAction::SeekCurrent) : state.position;
    }
    void restore_position(StreamState& state, Va offset) {
        if (state.file) cursor_action(state,StreamAction::SeekBegin,static_cast<std::int64_t>(offset));
        else state.position = static_cast<Word>(offset);
    }
    Va file_seek(StreamState& state, std::int64_t displacement, std::int64_t origin) {
        constexpr StreamAction operations[]{StreamAction::SeekBegin,StreamAction::SeekCurrent,StreamAction::SeekEnd};
        if (origin < 0 || origin > 2) fault("System.ArgumentException","invalid seek origin");
        const auto previous = state.append_floor ? stream_position(state) : 0;
        const auto position = cursor_action(state,operations[origin],displacement);
        if (position < state.append_floor) {
            restore_position(state,previous);
            fault("System.IO.IOException","seek before append start");
        }
        return position;
    }
    void file_stream_open(Value self, Value name, Va mode, Va access, Va share) {
        if (!host_.open) fail("guest file cursors unavailable");
        const auto path = string_view(name);
        if (path.empty() || trim(path).empty() || path.find(char16_t{}) != View::npos)
            fault("System.ArgumentException","invalid file path");
        if (mode < 1 || mode > 6 || access < 1 || access > 3 || (share & ~Va{7}))
            fault("System.ArgumentOutOfRangeException","invalid file mode, access or share");
        if (((mode == 1 || mode == 2 || mode == 5) && !(access & 2)) || (mode == 6 && access != 2))
            fault("System.ArgumentException","incompatible file mode and access");
        auto& owner = object(self,Item::Stream);
        if (owner.stream) fail("repeated stream constructor");
        owner.inner = full_path(path);
        const auto rights = (access & 1 ? 0x80000000u : 0u) | (access & 2 ? 0x40000000u : 0u);
        progress();
        // FileMode maps directly to Win32 creation dispositions except
        // Append, which opens or creates and then records an immutable floor.
        auto reply = host_.open(string_view(owner.inner),rights,static_cast<Word>(share),
                                mode == 6 ? 4u : static_cast<Word>(mode));
        if (reply.error) file_error(reply.error);
        if (!reply.cursor) fail("missing guest file cursor");
        heap_.grow(self,sizeof(StreamState));
        owner.stream = std::make_unique<StreamState>();
        auto& state = *owner.stream;
        state.readable = access & 1;
        state.writable = access & 2;
        state.file_backed = true;
        state.file = std::move(reply.cursor);
        if (mode == 6) state.append_floor = cursor_action(state,StreamAction::SeekEnd);
    }
    void file_stream_ctor(const Method& m, std::span<const Value> args) {
        if (args.size() < 3 || args.size() > 7 || m.signature.args[0].kind != String)
            fail("unsupported FileStream constructor");
        const auto mode = args[2].integer();
        const auto access = args.size() >= 4 ? args[3].integer() : mode == 6 ? 2 : 3;
        const auto share = args.size() >= 5 ? args[4].integer() : 1;
        if (args.size() >= 6 && args[5].integer() <= 0)
            fault("System.ArgumentOutOfRangeException","invalid file buffer size");
        if (args.size() == 7 && args[6].bits) fail("unsupported FileStream options");
        file_stream_open(args[0],args[1],mode,access,share);
    }
    Value file_factory(std::string_view name, std::span<const Value> args) {
        const auto self = allocate(Item::Stream);
        if (name == "OpenRead" && args.size() == 1) file_stream_open(self,args[0],3,1,1);
        else if (name == "OpenWrite" && args.size() == 1) file_stream_open(self,args[0],4,2,0);
        else if (name == "Create" && args.size() <= 2) {
            if (args.size() == 2 && args[1].integer() <= 0)
                fault("System.ArgumentOutOfRangeException","invalid file buffer size");
            file_stream_open(self,args[0],2,3,0);
        } else if (name == "Open" && args.size() >= 2 && args.size() <= 4) {
            const auto mode = args[1].integer();
            const auto access = args.size() >= 3 ? args[2].integer() : mode == 6 ? 2 : 3;
            file_stream_open(self,args[0],mode,access,args.size() >= 4 ? args[3].integer() : 0);
        } else fail("unsupported file factory " + std::string(name));
        return self;
    }
    std::vector<Byte> file_stream_read(StreamState& state, Va count) {
        if (!state.readable) fault("System.NotSupportedException","stream is write-only");
        // A malicious length prefix must not allocate an unbounded host
        // buffer. Limit the transient storage to a single managed payload.
        if (count > heap_limit) {
            const auto position = stream_position(state);
            const auto size = cursor_action(state,StreamAction::Length);
            count = std::min(count,size > position ? size-position : 0);
            if (count > heap_limit) fault("System.IO.IOException","file stream read too large");
        }
        std::vector<Byte> data(count);
        if (count) data.resize(cursor_action(state,StreamAction::Read,0,data));
        return data;
    }
    void file_stream_write(StreamState& state, Bytes data) {
        // The guest adapter uses one caller-owned scratch span for either
        // direction. Do not remove const from any managed source storage.
        std::array<Byte,4096> scratch;
        while (!data.empty()) {
            const auto count = std::min(data.size(),scratch.size());
            std::copy_n(data.begin(),count,scratch.begin());
            const auto written = cursor_action(state,StreamAction::Write,0,{scratch.data(),count});
            if (!written) fault("System.IO.IOException","short file write");
            data = data.subspan(written);
        }
    }
