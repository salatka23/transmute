// P/Invoke only supplies Win64 scalar words and bounded byte vectors to
// the guest process. No managed reference, Darwin pointer or native library
// handle is ever placed in a guest argument register.
    struct NativeSlot {
        Value owner;
        Byte kind, element;
        unsigned width;
        std::size_t count;
        bool input;
    };
    static unsigned native_width(Byte kind, Byte format, bool unicode) {
        if (kind == Boolean) {
            if (!format || format == 2) return 4; // Win32 BOOL
            if (format == 3 || format == 4) return 1;
            fail("unsupported native Boolean representation");
        }
        if (kind == Char) {
            if (format == 3 || format == 4) return 1;
            if (format == 5 || format == 6) return 2;
            if (!format) return unicode ? 2 : 1;
            fail("unsupported native character representation");
        }
        const unsigned width = primitive_size(kind);
        if (!width) fail("unsupported P/Invoke primitive type");
        if (format) {
            const auto code = kind == NativeInt ? 0x1f : kind == NativeUInt ? 0x20 : kind-1;
            if (code != format) fail("incompatible native scalar descriptor");
        }
        return width;
    }
    static Byte native_format(Bytes descriptor) {
        if (descriptor.empty()) return 0;
        if (descriptor.size() != 1) fail("malformed P/Invoke scalar descriptor");
        return descriptor.front();
    }
    static unsigned native_text_width(Bytes descriptor, bool unicode) {
        switch (native_format(descriptor)) {
        case 0: return unicode ? 2 : 1;
        case 0x14: case 0x30: return 1; // LPStr (guest ACP is UTF-8), LPUTF8Str
        case 0x15: case 0x16: return 2; // LPWStr and Windows LPTStr
        default: fail("unsupported P/Invoke string descriptor");
        }
    }
    static std::size_t native_count(Bytes descriptor, std::span<const Value> args, std::size_t length,
                                    Byte& element) {
        if (descriptor.empty()) return length;
        Reader in{descriptor};
        if (in.byte() != 0x2a) fail("expected LPArray descriptor");
        if (in.pos == descriptor.size()) return length;
        element = in.byte();
        if (element == 0x50) element = 0; // implicit native element type
        if (in.pos == descriptor.size()) return length;
        const auto index = in.compressed();
        const auto extra = in.pos == descriptor.size() ? 0 : in.compressed();
        const auto multiplier = in.pos == descriptor.size() ? 1 : in.compressed();
        if (in.pos != descriptor.size() || multiplier > 1) fail("malformed LPArray size");
        Va count = extra;
        if (multiplier) {
            if (index >= args.size()) fail("LPArray size parameter outside signature");
            const auto given = args[index].integer();
            if (given < 0) fail("negative LPArray element count");
            count += static_cast<Va>(given);
        }
        if (count > length) fail("LPArray size exceeds managed array");
        return count;
    }
    static Va load_native(Bytes data, unsigned width, std::size_t index) {
        Va bits{};
        for (unsigned j = 0; j < width; ++j) bits |= Va{data[index*width+j]} << (j*8);
        return bits;
    }
    static void store_native(std::vector<Byte>& data, unsigned width, std::size_t index, Va bits) {
        for (unsigned j = 0; j < width; ++j) data[index*width+j] = static_cast<Byte>(bits >> (j*8));
    }
    static Value native_result(Va bits, Byte kind, unsigned width) {
        if (kind == Boolean) return Value::i4((bits & (width == 1 ? 255u : UINT32_MAX)) != 0);
        return lane_value(bits,kind);
    }
    NativeSlot native_slot(const Method& m, std::span<const Value> args, std::size_t index) {
        const auto type = m.signature.args[index];
        const auto& param = m.parameters[index+1];
        const auto arg = args[index];
        const bool unicode = (m.mapping_flags & 4) != 0;
        NativeSlot slot{arg,type.kind,type.element,0,1,(param.flags & 3) != 2};
        if (type.kind == Vector) {
            const auto& array = require_array(arg);
            if (array.content.kind != type.element) fail("P/Invoke array element mismatch");
            Byte format{};
            slot.count = native_count(param.descriptor,args,array.elements.size(),format);
            slot.width = native_width(type.element,format,unicode);
        } else if (type.kind == ByRef) {
            if (!arg.address()) fail("expected managed reference for P/Invoke");
            slot.width = native_width(type.element,native_format(param.descriptor),unicode);
            const auto actual = dereference(arg);
            if (actual.kind != initial_scalar({type.element}).kind) fail("invalid P/Invoke reference type");
        } else if (type.kind == String || type.kind == Class) {
            slot.width = native_text_width(param.descriptor,unicode);
            if (type.kind == String) {
                if (param.flags & 2) fail("mutable P/Invoke string requires a StringBuilder");
                const auto input = string_view(arg);
                slot.count = 1 + (slot.width == 2 ? input.size() : narrow(input).size());
            } else {
                if (!type.image || type.image->type_name(type.token) != "System.Text.StringBuilder")
                    fail("unsupported P/Invoke reference class");
                const auto& builder = object(arg,Item::Builder);
                slot.count = 1 + static_cast<Va>(builder.capacity)*(slot.width == 2 ? 1 : 3);
            }
        } else fail("unsupported P/Invoke argument");
        return slot;
    }
    void marshal_input(const NativeSlot& slot, std::vector<Byte>& data) {
        if (!slot.input) return;
        const auto owner = slot.owner;
        if (slot.kind == String || slot.kind == Class) {
            const auto& input = object(owner).text;
            if (slot.width == 1) {
                const auto bytes = narrow(input);
                if (bytes.size() >= data.size()) fail("oversized P/Invoke text");
                std::copy(bytes.begin(),bytes.end(),data.begin());
            } else {
                if (input.size() >= slot.count) fail("oversized P/Invoke wide string");
                for (std::size_t i = 0; i < input.size(); ++i) store_native(data,2,i,input[i]);
            }
        } else if (slot.kind == ByRef) {
            store_native(data,slot.width,0,lane_bits(dereference(owner),slot.element));
        } else {
            const auto& values = require_array(owner).elements;
            for (std::size_t i = 0; i < slot.count; ++i)
                store_native(data,slot.width,i,lane_bits(values[i],slot.element));
        }
    }
    void marshal_output(const NativeSlot& slot, Bytes data) {
        if (data.size() != std::max<std::size_t>(1,slot.count)*slot.width)
            fail("P/Invoke buffer size changed");
        if (slot.kind == Class) {
            auto& target = object(slot.owner,Item::Builder);
            std::size_t length{};
            while (length < slot.count && load_native(data,slot.width,length)) ++length;
            if (length == slot.count) fail("unterminated native string output");
            Text updated;
            if (slot.width == 1) updated = decode_text(data.first(length),Codec::Utf8);
            else for (std::size_t i = 0; i < length; ++i)
                updated += static_cast<char16_t>(load_native(data,2,i));
            if (updated.size() > target.capacity) fail("P/Invoke output exceeds StringBuilder capacity");
            target.text = std::move(updated);
        } else if (slot.kind == ByRef) {
            assign(dereference(slot.owner),native_result(load_native(data,slot.width,0),slot.element,slot.width));
        } else if (slot.kind == Vector) {
            auto& values = require_array(slot.owner).elements;
            for (std::size_t i = 0; i < slot.count; ++i)
                values[i] = native_result(load_native(data,slot.width,i),slot.element,slot.width);
        } else fail("invalid P/Invoke output destination");
    }
    Value native(const Method& m, std::span<const Value> args) {
        if (args.size() > 32) fail("P/Invoke argument limit");
        if (m.parameters.size() != args.size()+1) fail("missing native signature");
        const auto integral = [](Byte kind) {
            return (kind >= Boolean && kind <= U8) || kind == NativeInt || kind == NativeUInt;
        };
        const auto kind = m.signature.result.kind;
        const bool unicode = (m.mapping_flags & 4) != 0;
        if (kind != Void && !integral(kind)) fail("unsupported P/Invoke result");
        const auto width = kind == Void ? 0 : native_width(kind,native_format(m.parameters[0].descriptor),unicode);
        std::vector<Va> words(args.size());
        std::vector<NativeBuffer> buffers;
        std::vector<NativeSlot> slots;
        Va total{};
        for (std::size_t i = 0; i < args.size(); ++i) {
            const auto arg = args[i];
            const auto& param = m.parameters[i+1];
            const auto type = m.signature.args[i].kind;
            if (integral(type)) {
                native_width(type,native_format(param.descriptor),unicode);
                words[i] = convert(arg,type).bits;
                continue;
            }
            if (arg == Value::ref() && (type == String || type == Class || type == Vector)) continue;
            const auto slot = native_slot(m,args,i);
            const bool output = type != String && (param.flags & 3) != 1;
            std::size_t j = 0;
            for (; j < slots.size(); ++j) {
                const auto& previous = slots[j];
                if (previous.owner != arg) continue;
                if (previous.kind == type && previous.width == slot.width &&
                    previous.count == slot.count && previous.element == slot.element) break;
                if (type != String) fail("incompatible P/Invoke aliases");
            }
            if (j < slots.size()) {
                auto& buffer = buffers[j];
                if (slot.input && !slots[j].input) {
                    marshal_input(slot,buffer.data);
                    slots[j].input = true;
                }
                buffer.aliases.push_back(i);
                buffer.write_back |= output;
                continue;
            }
            const auto bytes = std::max<std::size_t>(1,slot.count)*slot.width;
            if (bytes > heap_limit-total) fail("P/Invoke buffer limit");
            total += bytes;
            slots.push_back(slot);
            buffers.push_back({i,std::vector<Byte>(bytes),output,{}});
            marshal_input(slot,buffers.back().data);
        }
        if (buffers.empty() ? !host_.invoke : !host_.invoke_buffers) fail("no guest P/Invoke service");
        ++result_.native_calls;
        progress();
        const auto bits = buffers.empty() ? host_.invoke(m.dll,m.symbol,words)
                                          : host_.invoke_buffers(m.dll,m.symbol,words,buffers);
        for (std::size_t i = 0; i < buffers.size(); ++i)
            if (buffers[i].write_back) marshal_output(slots[i],buffers[i].data);
        return kind == Void ? Value{} : native_result(bits,kind,width);
    }
