// ECMA-335 I.8.5.2 and II.14.3. An unboxed enumeration uses its integral
// storage type on the evaluation stack. A box, array or Type handle retains
// the declaring image and TypeDef identity.
    struct Enumeration {
        Byte kind{};
        Va mask{};
        std::vector<std::pair<Va,Text>> literals;
    };
    std::map<Type,Enumeration> enumerations_;

    const Enumeration* enumeration(Type type) {
        if ((type.kind != Class && type.kind != ValueType) || !type.image || (type.token>>24) != 2)
            return nullptr;
        type.kind = ValueType;
        if (const auto it = enumerations_.find(type); it != enumerations_.end())
            return it->second.kind ? &it->second : nullptr;
        const auto& image = *type.image;
        const auto parent = image.base(type.token);
        heap_.keep(96);
        auto& info = enumerations_[type];
        if ((parent>>24) != 1 || image.type_name(parent) != "System.Enum") return nullptr;
        const auto [first,end] = image.members(type.token,true);
        for (auto i = first; i < end; ++i) {
            const auto flags = image.cell(4,i,0);
            if (flags & 0x10) {
                if (!(flags & 0x40)) fail("nonliteral enum constant");
                continue;
            }
            if (info.kind || !(flags & 0x400) || image.string(image.cell(4,i,1)) != "value__")
                fail("invalid enum value field");
            Reader signature{image.blob(image.cell(4,i,2))};
            if (signature.byte() != 6) fail("invalid enum field signature");
            info.kind = image.type(signature).kind;
            if (info.kind < I1 || info.kind > U8 || signature.pos != signature.bytes.size())
                fail("unsupported enum storage type");
            info.mask = UINT64_MAX >> (64-integer_bits(info.kind));
        }
        if (!info.kind) fail("missing enum value field");
        heap_.keep((end-first)*sizeof(std::pair<Va,Text>));
        info.literals.reserve(end-first-1);
        std::vector<bool> seen(end-first);
        for (Word rid = 1; rid <= image.count(11); ++rid) {
            const auto coded = image.cell(11,rid,1);
            const auto field = coded>>2;
            if ((coded&3) || field < first || field >= end) continue;
            const auto blob = image.blob(image.cell(11,rid,2));
            if (image.cell(11,rid,0) != info.kind || blob.size() != primitive_size(info.kind) ||
                !(image.cell(4,field,0)&0x10) || seen[field-first]) fail("invalid enum literal");
            seen[field-first] = true;
            Va bits{};
            for (std::size_t j = 0; j < blob.size(); ++j) bits |= Va{blob[j]} << (j*8);
            auto name = widen(image.string(image.cell(4,field,1)));
            heap_.keep(name.size()*sizeof(char16_t));
            info.literals.emplace_back(bits,std::move(name));
        }
        if (info.literals.size() != end-first-1) fail("enum constant missing its value");
        // GetValues and GetNames order by unsigned magnitude including
        // negative constants from narrow signed storage.
        std::stable_sort(info.literals.begin(),info.literals.end(),
                         [](const auto& a, const auto& b) { return a.first < b.first; });
        return &info;
    }
    Byte storage_kind(Type type) {
        if (const auto* info = enumeration(type)) return info->kind;
        return type.kind;
    }
    Text enum_text(const Enumeration& info, Value value, View spec = {}) {
        if (spec.empty() || spec == u"G" || spec == u"g") {
            for (const auto& [bits,name] : info.literals)
                if (bits == (value.bits & info.mask)) return name;
        } else if (spec == u"X" || spec == u"x") {
            const auto width = primitive_size(info.kind)*2;
            return widen(hex(value.bits & info.mask,width));
        } else if (spec != u"D" && spec != u"d") fault("System.FormatException","unsupported enum format");
        return format(value,info.kind);
    }
    Value enum_api(const Method& m, std::span<const Value> args) {
        if (args.empty()) fail("enum type argument missing");
        const auto type = m.signature.instance ? runtime_type(args[0]) : reflected_type(args[0]);
        const auto* info = enumeration(type);
        if (!info) fault("System.ArgumentException","expected enumeration type");
        const auto& method = m.name;
        if (m.signature.instance) {
            const auto scalar = object(args[0],Item::Box).elements.at(0);
            if (method == "ToString" && (args.size() == 1 || args.size() == 2))
                return text(enum_text(*info,scalar,args.size() == 2 ? string_view(args[1],true) : View{}));
            if (method == "HasFlag" && args.size() == 2) {
                if (args[1] == Value::ref()) fault("System.ArgumentNullException","null enum flag");
                const auto& flag = object(args[1],Item::Box);
                if (!assemblies_.same(type,flag.content)) fault("System.ArgumentException","incompatible flag type");
                const auto bits = flag.elements.at(0).bits & info->mask;
                return Value::i4((scalar.bits & bits) == bits);
            }
        } else if (method == "GetUnderlyingType" && args.size() == 1)
            return type_object({info->kind});
        else if ((method == "GetNames" || method == "GetValues") && args.size() == 1) {
            const bool names = method == "GetNames";
            const auto result = sequence(info->literals.size(),names ? Type{String} : type);
            auto& target = object(result).elements;
            for (std::size_t i = 0; i < target.size(); ++i) {
                const auto& [bits,name] = info->literals[i];
                target[i] = names ? text(name) : lane_value(bits,info->kind);
            }
            return result;
        } else if ((method == "GetName" || method == "IsDefined") && args.size() == 2) {
            if (args[1] == Value::ref()) fault("System.ArgumentNullException","null enum value");
            const auto& item = object(args[1]);
            if (item.tag == Item::Text && method == "IsDefined") {
                for (const auto& [bits,name] : info->literals) if (name == item.text) return Value::i4(1);
                return Value::i4(0);
            }
            if (item.tag != Item::Box ||
                (!assemblies_.same(item.content,type) && item.content.kind != info->kind))
                fault("System.ArgumentException","incompatible enum value");
            for (const auto& [bits,name] : info->literals)
                if ((item.elements.at(0).bits & info->mask) == bits)
                    return method == "GetName" ? text(name) : Value::i4(1);
            return method == "GetName" ? Value::ref() : Value::i4(0);
        } else if (method == "Parse" && (args.size() == 2 || args.size() == 3)) {
            const bool fold = args.size() == 3 && args[2].integer();
            auto input = trim(string_view(args[1]));
            if (input.empty()) fault("System.ArgumentException","empty enum name");
            if ((input[0] >= u'0' && input[0] <= u'9') || input[0] == u'-' || input[0] == u'+')
                return reflection_box(*parse_integer(info->kind,args[1],true),type);
            Va result{};
            for (;;) {
                const auto comma = input.find(u',');
                const auto part = trim(input.substr(0,comma));
                bool found{};
                for (const auto& [bits,name] : info->literals) {
                    if (fold ? mapped_case(part,true) == mapped_case(name,true) : part == name) {
                        result |= bits;
                        found = true;
                        break;
                    }
                }
                if (!found) fault("System.ArgumentException","invalid enum name");
                if (comma == View::npos) break;
                input.remove_prefix(comma+1);
            }
            return reflection_box(lane_value(result,info->kind),type);
        }
        fail("unsupported System.Enum member " + method);
    }
