// String positions and lengths are guest UTF-16 code units, including
// unpaired surrogates. UTF-8 conversion occurs only at host boundaries.
    using Text = std::u16string;
    using View = std::u16string_view;
    static constexpr std::size_t char_limit = Heap::limit/sizeof(char16_t);

    static bool whitespace(char16_t c) {
        return (c >= 9 && c <= 13) || c == 0x20 || c == 0x85 || c == 0xa0 || c == 0x1680 ||
               (c >= 0x2000 && c <= 0x200a) || c == 0x2028 || c == 0x2029 || c == 0x202f ||
               c == 0x205f || c == 0x3000;
    }
    static void append_text(Text& output, View piece) {
        if (piece.size() > char_limit-output.size()) fail("string length limit");
        output.append(piece);
    }
    static View slice(View s, Va start, Va length) {
        if (start > s.size() || length > s.size()-start)
            fault("System.ArgumentOutOfRangeException","invalid string range");
        return s.substr(start,length);
    }
    static Text repeat(char16_t ch, Va count) {
        if (count > char_limit) fail("string length limit");
        return Text(count,ch);
    }
    View string_view(Value value, bool nullable = false) {
        if (value.kind == Kind::Ref && !value.bits) {
            if (nullable) return {};
            fault("System.ArgumentNullException","null string");
        }
        return object(value,Item::Text).text;
    }
    Text characters(Value value) {
        if (value.kind == Kind::Int) return Text(1,static_cast<char16_t>(value.bits));
        const auto& array = require_array(value);
        if (array.content.kind != Char) fail("expected character array");
        Text s;
        s.reserve(array.elements.size());
        for (auto v : array.elements) s += static_cast<char16_t>(v.integer());
        return s;
    }
    Value make_string(const Method& ctor, std::span<const Value> args) {
        ++result_.methods;
        if (args.size() == 2 && ctor.signature.args[0].kind == Char)
            return text(repeat(args[0].integer(),nonnegative(args[1])));
        if ((args.size() == 1 || args.size() == 3) && ctor.signature.args[0].kind == Vector) {
            if (!args[0].bits && args.size() == 1) return text({});
            auto source = characters(args[0]);
            if (args.size() == 1) return text(std::move(source));
            return text(Text(slice(source,nonnegative(args[1]),nonnegative(args[2]))));
        }
        fail("unsupported managed string constructor");
    }
    static View trim(View input, View separators = {}, bool left = true, bool right = true) {
        auto matched = [&](char16_t ch) {
            return separators.empty() ? whitespace(ch) : separators.find(ch) != View::npos;
        };
        while (left && !input.empty() && matched(input.front())) input.remove_prefix(1);
        while (right && !input.empty() && matched(input.back())) input.remove_suffix(1);
        return input;
    }
    Value split(const Method& method, std::span<const Value> args) {
        const auto input = string_view(args[0]);
        Text separator;
        if (args.size() > 1 && (args[1].bits || args[1].kind != Kind::Ref)) separator = characters(args[1]);
        Va count = INT32_MAX, flags = 0;
        for (std::size_t i = 2; i < args.size(); ++i) {
            if (method.signature.args[i-1].kind == ValueType) flags = args[i].integer();
            else count = nonnegative(args[i]);
        }
        if (flags > 3) fault("System.ArgumentException","invalid split options");
        std::vector<View> pieces;
        auto at = [&](char16_t ch) {
            return separator.empty() ? whitespace(ch) : separator.find(ch) != View::npos;
        };
        std::size_t from{};
        while (count && from <= input.size()) {
            auto stop = from;
            while (stop < input.size() && !at(input[stop])) ++stop;
            auto piece = input.substr(from,stop-from);
            if (flags&2) piece = trim(piece);
            if (!(flags&1) || !piece.empty()) {
                if (pieces.size()+1 == count) {
                    piece = input.substr(from);
                    if (flags&2) piece = trim(piece);
                    pieces.push_back(piece);
                    break;
                }
                if (pieces.size() >= Heap::limit/sizeof(Item)) fail("string split limit");
                pieces.push_back(piece);
            }
            from = stop+1;
        }
        const auto result = sequence(pieces.size(),{String});
        auto& array = object(result).elements;
        for (std::size_t i = 0; i < pieces.size(); ++i) array[i] = text(Text(pieces[i]));
        return result;
    }
    Value join(std::span<const Value> args, bool delimited) {
        Text glue, result;
        if (delimited) {
            if (args.size() != 2 && args.size() != 4) fail("unsupported string join overload");
            glue = args.front().kind == Kind::Int ? characters(args.front()) : Text(string_view(args.front(),true));
            args = args.subspan(1);
        }
        if (delimited || (args.size() == 1 && args[0].kind == Kind::Ref && args[0].bits &&
                          object(args[0]).tag == Item::Sequence)) {
            if (!args.front().bits) fault("System.ArgumentNullException","null join input");
            const auto& values = object(args.front());
            if (values.tag != Item::Sequence && values.tag != Item::List) fail("unsupported string join input");
            const auto start = args.size() == 3 ? nonnegative(args[1]) : 0;
            const auto count = args.size() == 3 ? nonnegative(args[2]) : values.elements.size();
            check_range(values.elements.size(),start,count);
            args = std::span(values.elements).subspan(start,count);
        }
        bool first = true;
        for (auto value : args) {
            if (!first) append_text(result,glue);
            append_text(result,format(value));
            first = false;
        }
        return text(std::move(result));
    }
    Text replaced(View input, Value before, Value after) {
        if (before.kind == Kind::Int && after.kind == Kind::Int) {
            Text result(input);
            std::replace(result.begin(),result.end(),static_cast<char16_t>(before.bits),static_cast<char16_t>(after.bits));
            return result;
        }
        const auto pattern = string_view(before), replacement = string_view(after,true);
        if (pattern.empty()) fault("System.ArgumentException","empty replacement pattern");
        Text result;
        while (!input.empty()) {
            const auto at = input.find(pattern);
            append_text(result,input.substr(0,at));
            if (at == View::npos) break;
            append_text(result,replacement);
            input.remove_prefix(at+pattern.size());
        }
        return result;
    }
    char16_t mapped_character(char16_t ch, bool upper) const {
        if (ch > 127) {
            if (!host_.change_case) fail("guest Unicode casing unavailable");
            return host_.change_case(ch,upper);
        }
        if (upper && ch >= u'a' && ch <= u'z') return ch - 32;
        if (!upper && ch >= u'A' && ch <= u'Z') return ch + 32;
        return ch;
    }
    Text mapped_case(View source, bool upper) const {
        Text result(source);
        for (auto& ch : result) ch = mapped_character(ch,upper);
        return result;
    }
    static unsigned comparison_mode(Value comparison) {
        const auto mode = comparison.integer();
        if (mode < 0 || mode > 5) fault("System.ArgumentException","invalid StringComparison");
        return static_cast<unsigned>(mode);
    }
    static bool ignore_case(Value comparison) {
        const auto mode = comparison_mode(comparison);
        if (mode < 4) fail("culture-aware substring matching is unsupported");
        return mode == 5;
    }
    Value string_order(View a, View b, unsigned mode) {
        if (a == b) return Value::i4(0);
        if (mode >= 4) {
            for (std::size_t i = 0; i < std::min(a.size(),b.size()); ++i) {
                const auto x = mode == 5 ? mapped_character(a[i],true) : a[i];
                const auto y = mode == 5 ? mapped_character(b[i],true) : b[i];
                if (x != y) return Value::i4(x-y);
            }
            return Value::i4(a.size()-b.size());
        }
        // CurrentCulture and InvariantCulture select the same NLS services
        // as a Win32 caller. Explicit code-unit counts preserve embedded NUL.
        if (!host_.invoke_buffers) fail("guest NLS comparison unavailable");
        auto buffer = [](View s, std::size_t index) {
            NativeBuffer result{index,{},{},{}};
            result.data.reserve(2*s.size());
            for (char16_t ch : s) {
                result.data.push_back(static_cast<Byte>(ch));
                result.data.push_back(static_cast<Byte>(ch>>8));
            }
            return result;
        };
        NativeBuffer inputs[]{buffer(a,2),buffer(b,4)};
        const Va words[]{mode < 2 ? 0x400u : 0x7fu, mode&1, 0, a.size(), 0, b.size()};
        progress();
        ++result_.native_calls;
        const auto order = host_.invoke_buffers("kernel32.dll","CompareStringW",words,inputs);
        if (order < 1 || order > 3) fail("guest NLS comparison failed");
        return Value::i4(order-2);
    }
    Value string_compare(const Method& m, std::span<const Value> args) {
        const bool ranged = args.size() == 5 || args.size() == 6;
        if (!ranged && args.size() != 2 && args.size() != 3) fail("unsupported String.Compare overload");
        unsigned mode = m.name == "CompareOrdinal" ? 4 : 0;
        if (args.size() == 3 || args.size() == 6) {
            const auto kind = m.signature.args.back().kind;
            if (kind == Boolean) mode = args.back().integer() != 0;
            else if (kind == ValueType) mode = comparison_mode(args.back());
            else fail("unsupported String.Compare culture overload");
        }
        const auto lhs = args[0], rhs = args[ranged ? 2 : 1];
        if (!lhs.bits || !rhs.bits) return Value::i4((!!lhs.bits) - (!!rhs.bits));
        if (object(rhs).tag != Item::Text) fault("System.ArgumentException","expected string");
        auto a = string_view(lhs), b = string_view(rhs);
        if (ranged) {
            const auto i = nonnegative(args[1]), j = nonnegative(args[3]), n = nonnegative(args[4]);
            if (i > a.size() || j > b.size()) fault("System.ArgumentOutOfRangeException","invalid comparison offset");
            a = a.substr(i,n);
            b = b.substr(j,n);
        }
        return string_order(a,b,mode);
    }
    Value string_api(const Method& m, std::span<const Value> args) {
        const auto& name = m.name;
        if (name == "Format" && args.size() >= 2 && m.signature.args[0].kind == String)
            return text(composite(args));
        if (name == "Concat" || name == "Join") return join(args,name == "Join");
        if (args.size() == 1 && (name == "IsNullOrEmpty" || name == "IsNullOrWhiteSpace")) {
            const auto s = string_view(args.front(),true);
            return Value::i4(name == "IsNullOrEmpty" ? s.empty() : trim(s).empty());
        }
        if ((name == "Equals" || name == "op_Equality" || name == "op_Inequality") &&
            (args.size() == 2 || args.size() == 3)) {
            const auto mode = args.size() == 3 ? comparison_mode(args[2]) : 4;
            bool same = args[0] == args[1];
            if (!same && args[0].bits && args[1].bits && object(args[1]).tag == Item::Text)
                same = string_order(string_view(args[0]),string_view(args[1]),mode).bits == 0;
            return Value::i4(same != (name == "op_Inequality"));
        }
        if (name == "Compare" || name == "CompareOrdinal" || name == "CompareTo")
            return string_compare(m,args);
        if (!m.signature.instance || args.empty()) fail("unsupported System.String member " + name);
        const auto s = string_view(args[0]);
        if (name == "get_Length" && args.size() == 1) return Value::i4(s.size());
        if (name == "get_Chars" && args.size() == 2) {
            if (args[1].bits >= s.size()) fault("System.IndexOutOfRangeException","string index out of bounds");
            return Value::i4(s[args[1].bits]);
        }
        if (name == "ToString" && args.size() == 1) return args.front();
        if ((name == "ToUpperInvariant" || name == "ToLowerInvariant" ||
             name == "ToUpper" || name == "ToLower") && args.size() == 1)
            return text(mapped_case(s,name.starts_with("ToUpper")));
        if ((name == "Trim" || name == "TrimStart" || name == "TrimEnd") && args.size() <= 2) {
            Text chars;
            if (args.size() == 2 && (args[1].bits || args[1].kind != Kind::Ref)) chars = characters(args[1]);
            return text(Text(trim(s,chars,name != "TrimEnd",name != "TrimStart")));
        }
        if (name == "Split") return split(m,args);
        if (name == "Replace" && args.size() == 3) return text(replaced(s,args[1],args[2]));
        if ((name == "Substring" || name == "ToCharArray") && args.size() <= 3) {
            const auto start = args.size() > 1 ? nonnegative(args[1]) : 0;
            if (start > s.size()) fault("System.ArgumentOutOfRangeException","invalid string start");
            const auto part = slice(s,start,args.size() == 3 ? nonnegative(args[2]) : s.size()-start);
            if (name == "Substring") return part.size() == s.size() ? args.front() : text(Text(part));
            const auto result = sequence(part.size(),{Char});
            auto& out = object(result).elements;
            for (std::size_t i = 0; i < part.size(); ++i) out[i] = Value::i4(part[i]);
            return result;
        }
        if ((name == "Insert" || name == "Remove") && (args.size() == 2 || args.size() == 3)) {
            const auto at = nonnegative(args[1]);
            if (at > s.size() || (args.size() == 2 && at == s.size()))
                fault("System.ArgumentOutOfRangeException","invalid string start");
            Text result(s);
            if (name == "Insert") {
                if (args.size() != 3) fail("invalid Insert signature");
                const auto extra = string_view(args[2]);
                if (extra.size() > char_limit-s.size()) fail("string length limit");
                result.insert(at,extra);
            } else {
                const auto n = args.size() == 3 ? nonnegative(args[2]) : s.size()-at;
                slice(s,at,n);
                result.erase(at,n);
            }
            return text(std::move(result));
        }
        if ((name == "Contains" || name == "StartsWith" || name == "EndsWith" ||
             name == "IndexOf" || name == "LastIndexOf") && args.size() >= 2 && args.size() <= 4) {
            auto target = args[1].kind == Kind::Int ? characters(args[1]) : Text(string_view(args[1]));
            const bool mode = args.size() > 2 && m.signature.args.back().kind == ValueType;
            const auto count = args.size()-mode;
            Text folded;
            View input = s;
            if (mode && ignore_case(args.back())) {
                folded = mapped_case(s,true);
                input = folded;
                target = mapped_case(target,true);
            }
            if (name == "StartsWith" && count == 2) return Value::i4(input.starts_with(target));
            if (name == "EndsWith" && count == 2) return Value::i4(input.ends_with(target));
            if (name == "Contains" && count == 2) return Value::i4(input.find(target) != View::npos);
            if (name == "LastIndexOf" && count == 2) return Value::i4(input.rfind(target));
            if (name == "IndexOf") {
                const auto start = count > 2 ? nonnegative(args[2]) : 0;
                if (start > input.size()) fault("System.ArgumentOutOfRangeException","invalid search offset");
                const auto range = slice(input,start,count == 4 ? nonnegative(args[3]) : input.size()-start);
                const auto index = range.find(target);
                return Value::i4(index == View::npos ? UINT32_MAX : start+index);
            }
        }
        fail("unsupported System.String member " + name);
    }

    void builder_reserve(Value self, Va length, bool exact = false) {
        auto& builder = object(self,Item::Builder);
        if (length <= builder.capacity) return;
        if (length > char_limit) fail("string builder limit");
        if (!exact) length = std::min<Va>(char_limit,std::max<Va>(length,2*builder.capacity));
        const auto extra = (length-builder.capacity)*sizeof(char16_t);
        if (heap_.due(extra)) heap_.collect();
        heap_.grow(self,extra);
        builder.text.reserve(length);
        builder.capacity = length;
    }
    Value builder_api(const Method& m, std::span<const Value> args) {
        if (!m.signature.instance || args.empty()) fail("invalid StringBuilder method");
        const auto& name = m.name;
        const auto self = args[0];
        auto& builder = object(self,Item::Builder);
        auto& s = builder.text;
        if (name == ".ctor" && args.size() <= 3) {
            Va capacity = 16;
            View initial;
            if (args.size() > 1) {
                if (m.signature.args[0].kind == String) initial = string_view(args[1],true);
                else if (args.size() == 2) capacity = nonnegative(args[1]);
                else fail("unsupported bounded StringBuilder");
            }
            if (args.size() == 3) capacity = nonnegative(args[2]);
            builder_reserve(self,std::max<Va>(capacity ? capacity : 16,initial.size()),true);
            s = initial;
            return {};
        }
        if (name == "get_Length" && args.size() == 1) return Value::i4(s.size());
        if (name == "get_Capacity" && args.size() == 1) return Value::i4(builder.capacity);
        if (name == "set_Length" && args.size() == 2) {
            const auto length = nonnegative(args[1]);
            builder_reserve(self,length);
            s.resize(length);
            return {};
        }
        if (name == "get_Chars" && args.size() == 2) {
            if (args[1].bits >= s.size()) fault("System.IndexOutOfRangeException","invalid builder index");
            return Value::i4(s[args[1].bits]);
        }
        if (name == "set_Chars" && args.size() == 3) {
            if (args[1].bits >= s.size()) fault("System.ArgumentOutOfRangeException","invalid builder index");
            s[args[1].bits] = static_cast<char16_t>(args[2].integer());
            return {};
        }
        if (name == "Clear" && args.size() == 1) {
            s.clear();
            return self;
        }
        if (name == "ToString" && args.size() == 1) return text(s);
        if (name == "ToString" && args.size() == 3)
            return text(Text(slice(s,nonnegative(args[1]),nonnegative(args[2]))));
        if (name == "Remove" && args.size() == 3) {
            const auto start = nonnegative(args[1]), count = nonnegative(args[2]);
            slice(s,start,count);
            s.erase(start,count);
            return self;
        }
        if (name == "Replace" && args.size() == 3) {
            const auto updated = replaced(s,args[1],args[2]);
            builder_reserve(self,updated.size());
            s.assign(updated);
            return self;
        }
        if (name == "Insert" && args.size() == 3) {
            const auto at = nonnegative(args[1]);
            if (at > s.size()) fault("System.ArgumentOutOfRangeException","invalid insert position");
            const auto part = format(args[2],m.signature.args[1].kind);
            builder_reserve(self,s.size()+part.size());
            s.insert(at,part);
            return self;
        }
        Text part;
        if (name == "AppendFormat" && args.size() >= 3 && m.signature.args[0].kind == String)
            part = composite(args.subspan(1));
        else if (name == "AppendLine" && args.size() <= 2) {
            if (args.size() == 2) part = string_view(args[1],true);
            append_text(part,u"\r\n");
        } else if (name == "Append" && args.size() == 3 && m.signature.args[0].kind == Char)
            part = repeat(args[1].integer(),nonnegative(args[2]));
        else if (name == "Append" && (args.size() == 2 || args.size() == 4)) {
            const auto kind = m.signature.args[0].kind;
            if (kind == Vector && args[1].bits) part = characters(args[1]);
            else part = format(args[1],kind);
            if (args.size() == 4) part = Text(slice(part,nonnegative(args[2]),nonnegative(args[3])));
        } else fail("unsupported managed StringBuilder member " + name);
        builder_reserve(self,s.size()+part.size());
        s += part;
        return self;
    }

    Value char_api(const Method& m, std::span<const Value> args) {
        const auto& name = m.name;
        if (name == "ConvertFromUtf32" && args.size() == 1) {
            const auto code = args[0].integer();
            if (code < 0 || code > 0x10ffff || (code >= 0xd800 && code <= 0xdfff))
                fault("System.ArgumentOutOfRangeException","invalid UTF-32 scalar");
            if (code < 0x10000) return text(Text(1,static_cast<char16_t>(code)));
            const auto scalar = code-0x10000;
            return text(Text{static_cast<char16_t>(0xd800 + (scalar>>10)),
                             static_cast<char16_t>(0xdc00 + (scalar&1023))});
        }
        if (args.empty() || args.size() > 2) fail("unsupported Char overload");
        const bool string_arg = args[0].kind == Kind::Ref;
        char16_t a{}, b{};
        if (string_arg) {
            if (args.size() != 2) fail("invalid indexed Char operation");
            const auto s = string_view(args[0]);
            const auto at = nonnegative(args[1]);
            if (at >= s.size()) fault("System.ArgumentOutOfRangeException","invalid character index");
            a = s[at];
            if (at+1 < s.size()) b = s[at+1];
        } else {
            a = static_cast<char16_t>(args[0].integer());
            if (args.size() == 2) b = static_cast<char16_t>(args[1].integer());
        }
        const bool high = a >= 0xd800 && a <= 0xdbff, low = a >= 0xdc00 && a <= 0xdfff;
        const bool pair = high && b >= 0xdc00 && b <= 0xdfff;
        if (name == "IsWhiteSpace") return Value::i4(whitespace(a));
        if (name == "IsHighSurrogate") return Value::i4(high);
        if (name == "IsLowSurrogate") return Value::i4(low);
        if (name == "IsSurrogate") return Value::i4(high || low);
        if (name == "IsSurrogatePair") return Value::i4(pair);
        if (name == "ConvertToUtf32") {
            if (string_arg && !high && !low) return Value::i4(a);
            if (!pair) fault(string_arg ? "System.ArgumentException" : "System.ArgumentOutOfRangeException",
                             "invalid UTF-16 surrogate pair");
            return Value::i4(0x10000 + ((a-0xd800)<<10) + b-0xdc00);
        }
        if (name == "ToString" && args.size() == 1) return text(Text(1,a));
        if ((name == "ToUpperInvariant" || name == "ToLowerInvariant" ||
             name == "ToUpper" || name == "ToLower") && args.size() == 1)
            return Value::i4(mapped_character(a,name.starts_with("ToUpper")));
        fail("unsupported System.Char member " + name);
    }
