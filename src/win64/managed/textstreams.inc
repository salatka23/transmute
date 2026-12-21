// Readers and writers use the same Stream objects as binary I/O. Their
// decoded/pending UTF-16 lives in Item::text. The underlying stream, codec
// and optional newline string are ordinary traced references.
    static Item::Tag text_stream_class(std::string_view type) {
        if (type == "System.IO.StreamReader") return Item::StreamReader;
        if (type == "System.IO.StreamWriter") return Item::StreamWriter;
        if (type == "System.IO.StringReader") return Item::StringReader;
        if (type == "System.IO.StringWriter") return Item::StringWriter;
        return Item::Instance;
    }
    static bool text_writer(Item::Tag tag) {
        return tag == Item::StreamWriter || tag == Item::StringWriter;
    }
    static bool text_stream_matches(Item::Tag tag, std::string_view type) {
        return type == "System.IDisposable" || text_stream_class(type) == tag ||
               type == (text_writer(tag) ? "System.IO.TextWriter" : "System.IO.TextReader");
    }
    void open_text_stream(Value self, Value source, bool path, Value encoding, Va size,
                          bool detect, bool append, bool leave_open) {
        auto& owner = object(self);
        const bool writer = text_writer(owner.tag);
        if (owner.io) fail("repeated text stream constructor");
        if (!size) fault("System.ArgumentOutOfRangeException","invalid text stream buffer size");
        size = std::max<Va>(128,size);
        if (size > char_limit-4) fail("text stream buffer limit");
        if (encoding == Value::ref()) {
            if (writer) {
                encoding = allocate(Item::Encoding);
                object(encoding).encoding = {Codec::Utf8,false,true};
            } else encoding = framework_encoding(Codec::Utf8);
        }
        owner.encoding = encoding_info(encoding);
        if (source == Value::ref()) fault("System.ArgumentNullException","null text stream");
        if (path) {
            const auto stream = allocate(Item::Stream);
            file_stream_open(stream,source,writer ? (append ? 6 : 2) : 3,writer ? 2 : 1,1);
            source = stream;
        }
        auto& stream = object(source,Item::Stream);
        if (!stream.stream || !stream.stream->open || !(writer ? stream.stream->writable : stream.stream->readable))
            fault("System.ArgumentException","incompatible text stream");
        heap_.grow(self,sizeof(TextStreamState)+2*sizeof(Value)+(size+4)*sizeof(char16_t));
        owner.io = std::make_unique<TextStreamState>();
        owner.inner = source;
        owner.elements = {encoding,Value::ref()};
        auto& state = *owner.io;
        state.buffer = static_cast<Word>(size);
        state.leave_open = leave_open;
        state.detect = detect;
        state.initial = !writer || stream_position(*stream.stream) == 0;
    }
    Value text_file(std::string_view name, Value path) {
        const auto result = allocate(name == "OpenText" ? Item::StreamReader : Item::StreamWriter);
        open_text_stream(result,path,true,Value::ref(),1024,true,name == "AppendText",false);
        return result;
    }
    void text_stream_ctor(const Method& m, std::span<const Value> args) {
        const auto self = args[0];
        auto& owner = object(self);
        if (owner.io) fail("repeated text stream constructor");
        if (owner.tag == Item::StringReader || owner.tag == Item::StringWriter) {
            const bool writer = text_writer(owner.tag);
            if (args.size() == 1 && writer) {
                owner.inner = allocate(Item::Builder);
                builder_reserve(owner.inner,16,true);
            } else if (args.size() == 2) {
                if (args[1] == Value::ref()) fault("System.ArgumentNullException","null text source");
                object(args[1],writer ? Item::Builder : Item::Text);
                owner.inner = args[1];
            } else fail("unsupported string reader or writer constructor");
            heap_.grow(self,sizeof(TextStreamState)+2*sizeof(Value));
            owner.io = std::make_unique<TextStreamState>();
            owner.elements = {framework_encoding(Codec::Utf16LE),Value::ref()};
            return;
        }
        if (args.size() < 2) fail("missing underlying stream");
        const auto& types = m.signature.args;
        const bool writer = text_writer(owner.tag), path = types[0].kind == String;
        bool detect = true, append = false, leave = false;
        Value encoding = Value::ref();
        Va size = 1024;
        std::size_t next = 2;
        auto takes = [&](Byte kind) { return next < args.size() && types[next-1].kind == kind; };
        if (writer && path && takes(Boolean)) append = args[next++].integer() != 0;
        if (takes(Class)) {
            encoding = args[next++];
            if (encoding == Value::ref()) fault("System.ArgumentNullException","null text encoding");
        }
        if (!writer && takes(Boolean)) detect = args[next++].integer() != 0;
        if (takes(I4)) size = nonnegative(args[next++]);
        if (!path && takes(Boolean)) leave = args[next++].integer() != 0;
        if (next != args.size()) fail("unsupported text stream constructor");
        open_text_stream(self,args[1],path,encoding,size,detect,append,leave);
    }

    // Return the valid decoding boundary, withholding only the final
    // incomplete scalar. Invalid sequences remain the decoder's decision.
    static std::size_t complete_prefix(Bytes data, Codec codec) {
        const auto n = data.size();
        if (!n || codec == Codec::Ascii) return n;
        if (codec == Codec::Utf8) {
            auto start = n-1;
            while (start && n-start < 4 && (data[start]&0xc0) == 0x80) --start;
            const auto first = data[start];
            if (first < 0xc2 || first > 0xf4) return n;
            const std::size_t width = first < 0xe0 ? 2 : first < 0xf0 ? 3 : 4;
            return n-start < width ? start : n;
        }
        if (codec == Codec::Utf32LE || codec == Codec::Utf32BE) return n-n%4;
        const auto end = n-n%2;
        if (end && (data[end-(codec == Codec::Utf16LE ? 1 : 2)]&0xfc) == 0xd8) return end-2;
        return end;
    }
    Bytes text_preamble(Item& reader, Bytes input) {
        auto& state = *reader.io;
        state.initial = false;
        const auto expected = preamble(reader.encoding);
        const auto bytes = byte_view(expected);
        if (!bytes.empty() && input.size() >= bytes.size() &&
            std::equal(bytes.begin(),bytes.end(),input.begin())) return input.subspan(bytes.size());
        if (state.detect) {
            if (auto mark = detect_preamble(input)) {
                reader.elements[0] = framework_encoding(mark->first);
                reader.encoding = encoding_info(reader.elements[0]);
                return input.subspan(mark->second);
            }
        }
        return input;
    }
    View text_chunk(Item& reader) {
        auto& state = *reader.io;
        if (reader.tag == Item::StringReader) return string_view(reader.inner).substr(state.position);
        while (state.position == reader.text.size()) {
            auto data = stream_read(reader.inner,state.buffer);
            const bool eof = data.empty();
            state.short_read = data.size() < state.buffer;
            if (state.pending) data.insert(data.begin(),state.carry.begin(),state.carry.begin()+state.pending);
            state.pending = 0;
            if (data.empty()) return {};
            // A short read can split the BOM itself.
            if (state.initial && !eof && data.size() < 4) {
                std::copy(data.begin(),data.end(),state.carry.begin());
                state.pending = static_cast<Word>(data.size());
                continue;
            }
            const auto input = state.initial ? text_preamble(reader,data) : Bytes(data);
            const auto size = eof ? input.size() : complete_prefix(input,reader.encoding.codec);
            state.pending = static_cast<Word>(input.size()-size);
            if (state.pending) std::copy(input.begin()+size,input.end(),state.carry.begin());
            reader.text = decode_text(input.first(size),reader.encoding.codec,fallback(reader.encoding));
            state.position = 0;
        }
        return View(reader.text).substr(state.position);
    }
    Value read_text_stream(const Method& m, std::span<const Value> args, Item& reader) {
        auto& state = *reader.io;
        const auto& name = m.name;
        if (name == "DiscardBufferedData" && args.size() == 1 && reader.tag == Item::StreamReader) {
            reader.text.clear();
            state.position = state.pending = 0;
            return {};
        }
        if (args.size() == 1 && (name == "Peek" || name == "Read" || name == "get_EndOfStream")) {
            const auto view = text_chunk(reader);
            if (name == "get_EndOfStream") return Value::i4(view.empty());
            if (view.empty()) return Value::i4(UINT32_MAX);
            if (name == "Read") ++state.position;
            return Value::i4(view.front());
        }
        if (args.size() == 1 && (name == "ReadLine" || name == "ReadToEnd")) {
            const bool line = name == "ReadLine";
            Text result;
            while (true) {
                const auto part = text_chunk(reader);
                if (part.empty()) {
                    if (line && result.empty()) return Value::ref();
                    break;
                }
                const auto end = line ? part.find_first_of(u"\r\n") : View::npos;
                append_text(result,part.substr(0,end));
                if (end != View::npos) {
                    const bool cr = part[end] == '\r';
                    state.position += static_cast<Word>(end+1);
                    if (cr && text_chunk(reader).starts_with(u'\n')) ++state.position;
                    break;
                }
                state.position += static_cast<Word>(part.size());
            }
            return text(std::move(result));
        }
        if ((name == "Read" || name == "ReadBlock") && args.size() == 4) {
            auto& target = require_array(args[1]);
            if (target.content.kind != Char) fail("expected character buffer");
            const auto start = nonnegative(args[2]), count = nonnegative(args[3]);
            check_range(target.length(),start,count);
            Va written{};
            while (written < count) {
                const auto part = text_chunk(reader);
                if (part.empty()) break;
                const auto n = std::min<Va>(count-written,part.size());
                for (Va i = 0; i < n; ++i) target.elements[start+written+i] = Value::i4(part[i]);
                state.position += static_cast<Word>(n);
                written += n;
                if (state.short_read && name == "Read") break;
            }
            return Value::i4(written);
        }
        fail("unsupported text reader member " + name);
    }

    void flush_writer(Item& writer, bool final, bool flush_stream) {
        if (writer.tag == Item::StringWriter) return;
        auto& state = *writer.io;
        if (state.initial) {
            const auto mark = preamble(writer.encoding);
            if (!mark.empty()) stream_write(writer.inner,byte_view(mark));
            state.initial = false;
        }
        // AutoFlush drains bytes without finalizing the encoder. Hold a
        // high surrogate for the next Write even across a full buffer.
        auto count = writer.text.size();
        if (!final && count && writer.encoding.codec != Codec::Ascii &&
            (writer.text.back()&0xfc00) == 0xd800) --count;
        if (count) {
            const auto bytes = encode_text(View(writer.text).substr(0,count),writer.encoding.codec,
                                           fallback(writer.encoding));
            stream_write(writer.inner,byte_view(bytes));
            writer.text.erase(0,count);
        }
        if (flush_stream) {
            auto& stream = stream_state(writer.inner,true);
            if (stream.file) cursor_action(stream,StreamAction::Flush);
        }
    }
    void write_text(Item& writer, View part) {
        if (writer.tag == Item::StringWriter) {
            auto& output = object(writer.inner,Item::Builder).text;
            builder_reserve(writer.inner,output.size()+part.size());
            append_text(output,part);
            return;
        }
        const auto size = writer.io->buffer;
        while (!part.empty()) {
            if (writer.text.size() == size) flush_writer(writer,false,false);
            const auto n = std::min<std::size_t>(part.size(),size-writer.text.size());
            writer.text.append(part.substr(0,n));
            part.remove_prefix(n);
        }
    }
    View writer_newline(const Item& writer) {
        return writer.elements[1].bits ? string_view(writer.elements[1]) : View(u"\r\n");
    }
    Value write_text_stream(const Method& m, std::span<const Value> args, Item& writer) {
        auto& state = *writer.io;
        const auto& name = m.name;
        if (name == "Flush" && args.size() == 1) {
            flush_writer(writer,true,true);
            return {};
        }
        if (name == "get_AutoFlush" && args.size() == 1) return Value::i4(state.auto_flush);
        if (name == "set_AutoFlush" && args.size() == 2) {
            state.auto_flush = args[1].integer() != 0;
            if (state.auto_flush) flush_writer(writer,false,true);
            return {};
        }
        if (name == "get_NewLine" && args.size() == 1) return text(Text(writer_newline(writer)));
        if (name == "set_NewLine" && args.size() == 2) {
            string_view(args[1],true);
            writer.elements[1] = args[1];
            return {};
        }
        if (name == "Write" || name == "WriteLine") {
            if (args.size() == 2) {
                const auto kind = m.signature.args[0].kind;
                if (kind == Vector && args[1].bits) write_text(writer,characters(args[1]));
                else if (kind == String) write_text(writer,string_view(args[1],true));
                else write_text(writer,format(args[1],kind));
            } else if (args.size() > 2 && m.signature.args[0].kind == String) {
                write_text(writer,composite(args.subspan(1)));
            } else if (args.size() == 4 && m.signature.args[0].kind == Vector) {
                const auto data = characters(args[1]);
                write_text(writer,slice(data,nonnegative(args[2]),nonnegative(args[3])));
            } else if (args.size() != 1 || name != "WriteLine") fail("unsupported managed text output");
            if (name == "WriteLine") write_text(writer,writer_newline(writer));
            if (state.auto_flush) flush_writer(writer,false,true);
            return {};
        }
        fail("unsupported text writer member " + name);
    }
    Value text_stream_api(const Method& m, std::span<const Value> args) {
        if (!m.signature.instance || args.empty()) fail("invalid managed text stream call");
        auto& owner = object(args[0]);
        if (!text_stream_matches(owner.tag,m.type)) fail("incompatible managed text stream");
        if (m.name == ".ctor") {
            text_stream_ctor(m,args);
            return {};
        }
        if (!owner.io) fail("uninitialized managed text stream");
        const auto writer = text_writer(owner.tag);
        auto& state = *owner.io;
        if (args.size() == 1) {
            if (m.name == "Dispose" || m.name == "Close") {
                if (!state.open) return {};
                auto close = [&] {
                    state.open = false;
                    if ((owner.tag == Item::StreamReader || owner.tag == Item::StreamWriter) && !state.leave_open)
                        close_stream(*object(owner.inner,Item::Stream).stream);
                };
                try {
                    if (writer) flush_writer(owner,true,true);
                } catch (...) {
                    close();
                    throw;
                }
                close();
                return {};
            }
            if (m.name == "get_BaseStream") return owner.inner;
            if (m.name == "get_Encoding" || m.name == "get_CurrentEncoding") return owner.elements[0];
            if (owner.tag == Item::StringWriter) {
                if (m.name == "GetStringBuilder") return owner.inner;
                if (m.name == "ToString") return text(object(owner.inner,Item::Builder).text);
            }
        }
        if (!state.open) fault("System.ObjectDisposedException","closed text stream");
        return writer ? write_text_stream(m,args,owner) : read_text_stream(m,args,owner);
    }
