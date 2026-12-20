// The guest runtime owns path translation, sharing and the actual file
// objects. No managed path is passed to the host filesystem by this layer.
    FileReply file_request(FileAction action, View path, Bytes data = {}) {
        if (!host_.file) fail("guest file service unavailable");
        progress();
        auto reply = host_.file(action,path,data);
        if (!reply.error || action == FileAction::Exists) return reply;
        if (reply.error == 2 && action == FileAction::Delete) return {};
        file_error(reply.error);
    }
    [[noreturn]] static void file_error(Word code) {
        switch (code) {
        case 2: fault("System.IO.FileNotFoundException","file not found");
        case 3: case 15: case 267:
            fault("System.IO.DirectoryNotFoundException","directory not found");
        case 5: fault("System.UnauthorizedAccessException","access denied");
        case 38: fault("System.IO.EndOfStreamException","unexpected end of file");
        case 123: case 1113: fault("System.ArgumentException","invalid file path");
        case 206: fault("System.IO.PathTooLongException","file path too long");
        case 223: fault("System.IO.IOException","file too large");
        default: fault("System.IO.IOException","file operation failed");
        }
    }
    static Text file_decode(Bytes data, EncodingInfo info) {
        // Test the longest preambles first: UTF-32LE begins with the entire
        // UTF-16LE preamble. A BOM overrides the reader's default codec.
        if (data.size() >= 4) {
            if (data[0] == 255 && data[1] == 254 && !data[2] && !data[3])
                return decode_text(data.subspan(4),Codec::Utf32LE);
            if (!data[0] && !data[1] && data[2] == 254 && data[3] == 255)
                return decode_text(data.subspan(4),Codec::Utf32BE);
        }
        if (data.size() >= 3 && data[0] == 239 && data[1] == 187 && data[2] == 191)
            return decode_text(data.subspan(3),Codec::Utf8);
        if (data.size() >= 2 && data[0] == 255 && data[1] == 254)
            return decode_text(data.subspan(2),Codec::Utf16LE);
        if (data.size() >= 2 && data[0] == 254 && data[1] == 255)
            return decode_text(data.subspan(2),Codec::Utf16BE);
        return decode_text(data,info.codec,fallback(info));
    }
    Value byte_array(Bytes bytes) {
        const auto array = sequence(bytes.size(),{U1});
        auto& target = object(array).elements;
        for (std::size_t i = 0; i < bytes.size(); ++i) target[i] = Value::i4(bytes[i]);
        return array;
    }
    std::vector<Byte> byte_data(Value value) {
        const auto& array = require_array(value);
        if (array.content.kind != U1) fail("expected byte array");
        std::vector<Byte> result;
        result.reserve(array.elements.size());
        for (auto v : array.elements) result.push_back(static_cast<Byte>(v.integer()));
        return result;
    }
    Value file_lines(View input) {
        // Pass one counts the exact slots without creating temporary guest
        // strings. Both CR and LF end a line, and CRLF is one terminator.
        auto each = [&](auto emit) {
            for (std::size_t start = 0; start < input.size();) {
                const auto end = input.find_first_of(u"\r\n",start);
                emit(input.substr(start,end-start));
                if (end == View::npos) break;
                start = end+1;
                if (input[end] == '\r' && start < input.size() && input[start] == '\n') ++start;
            }
        };
        std::size_t count{};
        each([&](View) { ++count; });
        const auto array = sequence(count,{String});
        auto& target = object(array).elements;
        std::size_t index{};
        each([&](View s) { target[index++] = text(Text(s)); });
        return array;
    }
    Value file_api(const Method& m, std::span<const Value> args) {
        if (m.signature.instance || args.empty() || m.signature.args.front().kind != String)
            fail("unsupported System.IO.File signature");
        const auto& name = m.name;
        if (name == "Open" || name == "OpenRead" || name == "OpenWrite" || name == "Create")
            return file_factory(name,args);
        const bool exists = name == "Exists" && args.size() == 1;
        const auto path = string_view(args.front(),exists);
        if (path.empty() || path.find(char16_t{}) != View::npos) {
            if (exists) return Value::i4(0);
            fault("System.ArgumentException","invalid file path");
        }
        if (exists) return Value::i4(!file_request(FileAction::Exists,path).error);
        if (name == "Delete" && args.size() == 1) {
            file_request(FileAction::Delete,path);
            return {};
        }
        if (args.size() == 1 && name == "ReadAllBytes")
            return byte_array(file_request(FileAction::Read,path).data);
        if ((args.size() == 1 || args.size() == 2) && (name == "ReadAllText" || name == "ReadAllLines")) {
            const auto info = args.size() == 2 ? encoding_info(args[1]) : EncodingInfo{};
            auto decoded = file_decode(file_request(FileAction::Read,path).data,info);
            if (name == "ReadAllLines") return file_lines(decoded);
            return text(std::move(decoded));
        }
        if (args.size() == 2 && name == "WriteAllBytes") {
            const auto data = byte_data(args[1]);
            file_request(FileAction::Write,path,data);
            return {};
        }
        if ((args.size() == 2 || args.size() == 3) && (name == "WriteAllText" || name == "AppendAllText" ||
                                                       name == "WriteAllLines" || name == "AppendAllLines")) {
            Text joined;
            View input;
            if (name.ends_with("Lines")) {
                if (args[1] == Value::ref()) fault("System.ArgumentNullException","null lines");
                const auto& list = object(args[1]);
                if ((list.tag != Item::Sequence && list.tag != Item::List) || list.content.kind != String)
                    fail("unsupported line collection");
                for (auto line : list.elements) {
                    append_text(joined,string_view(line,true));
                    append_text(joined,u"\r\n");
                }
                input = joined;
            } else input = string_view(args[1],true);
            const auto info = args.size() == 3 ? encoding_info(args[2]) : EncodingInfo{Codec::Utf8,false,true};
            const auto action = name.starts_with("Append") ? FileAction::Append : FileAction::Write;
            auto data = encode_text(input,info.codec,fallback(info));
            if (info.preamble) {
                auto prefix = preamble(info);
                if (action == FileAction::Append) {
                    // Carry the exact preamble length. UTF-16LE followed
                    // by U+0000 is indistinguishable from UTF-32LE by bytes.
                    prefix.insert(0,1,static_cast<char>(prefix.size()));
                    data.insert(0,prefix);
                    file_request(FileAction::AppendEncoded,path,byte_view(data));
                    return {};
                }
                data.insert(0,prefix);
            }
            file_request(action,path,byte_view(data));
            return {};
        }
        fail("unsupported System.IO.File member " + name);
    }
