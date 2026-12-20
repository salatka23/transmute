// BinaryReader and BinaryWriter share the exact same stream cursor as the
// caller. Scalars are little-endian. String lengths count encoded bytes,
// excluding both the seven-bit prefix itself and any encoding preamble.
    static void end_of_stream() {
        fault("System.IO.EndOfStreamException","unexpected end of stream");
    }
    Va binary_bits(Value stream, unsigned width) {
        const auto bytes = stream_read(stream,width);
        if (bytes.size() != width) end_of_stream();
        Va bits{};
        for (unsigned i = 0; i < width; ++i) bits |= Va{bytes[i]} << (i*8);
        return bits;
    }
    Word read_seven(Value stream) {
        Word result{};
        for (unsigned n = 0; n < 5; ++n) {
            const auto part = static_cast<Word>(binary_bits(stream,1));
            if (n == 4 && part > 15) break;
            result |= (part & 127) << (7*n);
            if (!(part & 128)) return result;
        }
        fault("System.FormatException","invalid seven-bit integer");
    }
    void write_seven(Value stream, Word n) {
        Byte bytes[5];
        unsigned count{};
        do {
            const auto bits = n & 127;
            n >>= 7;
            bytes[count++] = static_cast<Byte>(bits | (n ? 128 : 0));
        } while (n);
        stream_write(stream,{bytes,count});
    }
    Text binary_chars(Value stream, EncodingInfo info, Va count) {
        auto& state = stream_state(stream);
        Text output;
        while (output.size() < count) {
            const auto position = stream_position(state);
            const auto data = stream_read(stream,4);
            if (data.empty()) break;
            std::size_t width = 1;
            if (info.codec == Codec::Utf8) {
                if (data[0] >= 0xc2 && data[0] <= 0xf4) {
                    const std::size_t limit = data[0] < 0xe0 ? 2 : data[0] < 0xf0 ? 3 : 4;
                    while (width < data.size() && width < limit && (data[width] & 0xc0) == 0x80) ++width;
                }
            } else if (info.codec == Codec::Utf16LE || info.codec == Codec::Utf16BE) {
                width = 2;
                if (data.size() >= 4) {
                    const auto high = info.codec == Codec::Utf16LE ? 1 : 0;
                    if ((data[high] & 0xfc) == 0xd8 && (data[high+2] & 0xfc) == 0xdc) width = 4;
                }
            } else if (info.codec != Codec::Ascii) width = 4;
            if (width < data.size()) restore_position(state,position+width);
            const auto chars = decode_text(Bytes(data).first(std::min(width,data.size())),info.codec,fallback(info));
            if (output.size()+chars.size() > count)
                fault("System.ArgumentException","insufficient character buffer");
            append_text(output,chars);
        }
        return output;
    }
    Value binary_read(const Method& m, std::span<const Value> args, const Item& reader) {
        const auto stream = reader.inner;
        const auto info = reader.encoding;
        const auto& name = m.name;
        if (name == "ReadBytes" && args.size() == 2) return byte_array(stream_read(stream,nonnegative(args[1])));
        if (name == "ReadChars" && args.size() == 2)
            return encoding_output(View(binary_chars(stream,info,nonnegative(args[1]))),Char,info.codec,{});
        if (name == "Read" && args.size() == 4) {
            auto& target = require_array(args[1]);
            if (target.content.kind == U1) {
                const Value actual[]{stream,args[1],args[2],args[3]};
                return stream_api(m,actual);
            }
            if (target.content.kind != Char) fail("invalid binary read buffer");
            const auto start = nonnegative(args[2]), count = nonnegative(args[3]);
            check_range(target.elements.size(),start,count);
            const auto chars = binary_chars(stream,info,count);
            for (std::size_t i = 0; i < chars.size(); ++i) target.elements[start+i] = Value::i4(chars[i]);
            return Value::i4(chars.size());
        }
        if (args.size() != 1) fail("unsupported binary reader overload " + name);
        if (name == "ReadString") {
            const auto length = read_seven(stream);
            if (length > INT32_MAX) fault("System.IO.IOException","negative binary string length");
            const auto bytes = stream_read(stream,length);
            if (bytes.size() != length) end_of_stream();
            return text(decode_text(bytes,info.codec,fallback(info)));
        }
        if (name == "Read7BitEncodedInt") return Value::i4(read_seven(stream));
        if (name == "PeekChar" || name == "ReadChar" || name == "Read") {
            auto& state = stream_state(stream);
            const auto saved = stream_position(state);
            Text chars;
            try {
                chars = binary_chars(stream,info,1);
            } catch (...) {
                restore_position(state,saved);
                throw;
            }
            if (name == "PeekChar") restore_position(state,saved);
            if (chars.empty() && name == "ReadChar") end_of_stream();
            return Value::i4(chars.empty() ? UINT32_MAX : chars.front());
        }
        for (const auto& [method,kind] : std::initializer_list<std::pair<std::string_view,Byte>>{
                 {"ReadBoolean",Boolean},{"ReadByte",U1},{"ReadSByte",I1},{"ReadInt16",I2},{"ReadUInt16",U2},
                 {"ReadInt32",I4},{"ReadUInt32",U4},{"ReadInt64",I8},{"ReadUInt64",U8},{"ReadSingle",R4},
                 {"ReadDouble",R8}}) {
            if (method != name) continue;
            const auto bits = binary_bits(stream,primitive_size(kind));
            return kind == Boolean ? Value::i4(bits != 0) : lane_value(bits,kind);
        }
        fail("unsupported binary reader member " + name);
    }
    Value binary_write(const Method& m, std::span<const Value> args, const Item& writer) {
        const auto stream = writer.inner;
        const auto info = writer.encoding;
        if (m.name == "Flush" && args.size() == 1) {
            auto& state = stream_state(stream,true);
            if (state.file) cursor_action(state,StreamAction::Flush);
            return {};
        }
        if (m.name == "Seek" && args.size() == 3) {
            const Value actual[]{stream,args[1],args[2]};
            return stream_api(m,actual);
        }
        if (m.name == "Write7BitEncodedInt" && args.size() == 2) {
            write_seven(stream,static_cast<Word>(args[1].integer()));
            return {};
        }
        if (m.name != "Write" || (args.size() != 2 && args.size() != 4))
            fail("unsupported binary writer member " + m.name);
        const auto kind = m.signature.args[0].kind;
        if (kind == Vector && require_array(args[1]).content.kind == U1) {
            if (args.size() == 2) stream_write(stream,byte_data(args[1]));
            else {
                const Value actual[]{stream,args[1],args[2],args[3]};
                return stream_api(m,actual);
            }
        } else if (kind == String || kind == Char || kind == Vector) {
            Text buffer;
            View input;
            if (kind == String) input = string_view(args[1]);
            else {
                buffer = characters(args[1]);
                input = encoding_slice(View(buffer),args.subspan(2));
                if (kind == Char && input.size() == 1 && input[0] >= 0xd800 && input[0] <= 0xdfff)
                    fault("System.ArgumentException","isolated surrogate");
            }
            const auto data = encode_text(input,info.codec,fallback(info));
            if (kind == String) write_seven(stream,static_cast<Word>(data.size()));
            stream_write(stream,byte_view(data));
        } else {
            const auto width = primitive_size(kind);
            if (!width || args.size() != 2) fail("unsupported binary scalar type");
            const auto bits = kind == Boolean ? Va{args[1].bits != 0} : lane_bits(args[1],kind);
            Byte bytes[8];
            for (unsigned i = 0; i < width; ++i) bytes[i] = static_cast<Byte>(bits >> (i*8));
            stream_write(stream,{bytes,width});
        }
        return {};
    }
    Value binary_api(const Method& m, std::span<const Value> args) {
        if (!m.signature.instance || args.empty()) fail("invalid binary adapter call");
        auto& adapter = object(args[0]);
        const bool reader = adapter.tag == Item::BinaryReader;
        if (!reader && adapter.tag != Item::BinaryWriter) fail("invalid binary adapter receiver");
        if (m.name == ".ctor") {
            if (args.size() < 2 || args.size() > 4 || adapter.stream) fail("unsupported binary adapter constructor");
            if (args[1] == Value::ref()) fault("System.ArgumentNullException","null stream");
            const auto& stream = object(args[1],Item::Stream);
            if (!stream.stream || !stream.stream->open || (reader ? !stream.stream->readable : !stream.stream->writable))
                fault("System.ArgumentException","incompatible binary stream");
            adapter.inner = args[1];
            adapter.encoding = args.size() > 2 ? encoding_info(args[2]) : EncodingInfo{Codec::Utf8,false,!reader};
            heap_.grow(args[0],sizeof(StreamState));
            adapter.stream = std::make_unique<StreamState>();
            adapter.stream->leave_open = args.size() == 4 && args[3].integer();
            return {};
        }
        if (!adapter.stream) fail("uninitialized binary adapter");
        if ((m.name == "Dispose" || m.name == "Close") && args.size() == 1) {
            if (adapter.stream->open && !adapter.stream->leave_open)
                close_stream(*object(adapter.inner,Item::Stream).stream);
            if (reader) adapter.inner = Value::ref();
            adapter.stream->open = !reader && adapter.stream->leave_open;
            return {};
        }
        if (m.name == "get_BaseStream" && args.size() == 1) return adapter.inner;
        if (!adapter.stream->open) fault("System.ObjectDisposedException","closed binary adapter");
        return reader ? binary_read(m,args,adapter) : binary_write(m,args,adapter);
    }
