// Keep dictionary entries in insertion slots (reusing removed slots first).
// The index contains no guest references. GC traces the adjacent key/value
// slots, the same storage used by value-copying enumerators.
    static constexpr std::string_view dictionary_name = "System.Collections.Generic.Dictionary`2";
    static constexpr std::string_view dictionary_iterator = "System.Collections.Generic.Dictionary`2+Enumerator";
    static constexpr std::string_view pair_name = "System.Collections.Generic.KeyValuePair`2";

    static bool pair_type(const Metadata& image, Token token) {
        return (token >> 24) == 1 && image.type_name(token) == pair_name;
    }
    Value make_pair(Type type, Value key, Value value) {
        if (!type.image || !pair_type(*type.image,type.token)) fail("expected KeyValuePair");
        auto result = initial(type);
        const auto backing = storage(result);
        heap_.grow(backing,2*64);
        auto& fields = object(backing).fields;
        fields.emplace(0,copy(key));
        fields.emplace(1,copy(value));
        return result;
    }
    Value pair_api(const Method& m, std::span<const Value> args, const Context& context) {
        if (!m.signature.instance || args.empty() || !args.front().address() || context.owner.size() != 2)
            fail("invalid KeyValuePair call");
        auto& pair = dereference(args.front());
        if (pair.kind != Kind::Record || !pair.shape || pair.shape > classes_.size()) fail("invalid KeyValuePair");
        const auto& type = classes_[pair.shape-1];
        if (!pair_type(*type.image,type.definition)) fail("invalid KeyValuePair receiver");
        if (m.name == ".ctor" && args.size() == 3) {
            assign(pair,make_pair({ValueType,0,type.definition,type.image},args[1],args[2]));
            return {};
        }
        if (args.size() == 1 && (m.name == "get_Key" || m.name == "get_Value")) {
            const Word index = m.name == "get_Value";
            if (!pair.bits) return initial(context.owner[index]);
            const auto& fields = object(storage(pair)).fields;
            if (!fields.contains(index)) return initial(context.owner[index]);
            return copy(fields.at(index));
        }
        fail("unsupported KeyValuePair member " + m.name);
    }

    void dictionary_reserve(Value self, std::size_t count) {
        auto& owner = object(self,Item::Dictionary);
        if (count <= owner.capacity) return;
        // Two traced slots, plus bucket pointer, hash node and free-list space.
        constexpr std::size_t per_entry = 2*sizeof(Value)+6*sizeof(void*)+sizeof(Word);
        if (count > Heap::limit/per_entry) fail("managed dictionary limit");
        const auto bytes = (count-owner.capacity)*per_entry;
        if (heap_.due(bytes)) heap_.collect();
        heap_.grow(self,bytes);
        owner.elements.reserve(2*count);
        owner.dictionary->buckets.reserve(count);
        owner.dictionary->free.reserve(count);
        owner.capacity = static_cast<Word>(count);
    }
    std::size_t dictionary_hash(Value key, bool folded) {
        if (key.kind == Kind::Record) fail("unsupported value type dictionary key");
        if (key.kind == Kind::Ref) {
            if (!key.bits) fault("System.ArgumentNullException","null dictionary key");
            const auto& item = object(key);
            if (item.tag == Item::Text) {
                if (folded) return std::hash<View>{}(mapped_case(item.text,true));
                return std::hash<View>{}(item.text);
            }
            if (item.tag == Item::Box) {
                key = item.elements.at(0);
                if (key.kind == Kind::Record) fail("unsupported boxed value type dictionary key");
            }
        }
        if (key.kind == Kind::Float) {
            if (key.real() == 0) return 0; // +0 and -0 compare equal
            if (std::isnan(key.real())) return std::hash<Va>{}(0x7ff8000000000000ull);
        }
        return std::hash<Va>{}(key.bits);
    }
    Value dictionary_api(const Method& m, std::span<const Value> args, const Context& context) {
        if (!m.signature.instance || args.empty() || context.owner.size() != 2) fail("invalid dictionary method");
        const auto self = args[0];
        auto& owner = object(self,Item::Dictionary);
        auto& dict = *owner.dictionary;
        if (!assemblies_.same(owner.content,context.owner[0]) || !assemblies_.same(dict.value,context.owner[1]))
            fail("invalid generic dictionary receiver");
        auto& slots = owner.elements;
        const auto& name = m.name;
        if (name == ".ctor") {
            std::size_t next = 1;
            if (args.size() > next && m.signature.args[0].kind == I4) {
                const auto capacity = args[next++].integer();
                if (capacity < 0) fault("System.ArgumentOutOfRangeException","negative dictionary capacity");
                dictionary_reserve(self,capacity);
            }
            if (next < args.size()) {
                const auto type = m.signature.args[next-1];
                if (type.kind != Class || !type.image ||
                    type.image->type_name(type.token) != "System.Collections.Generic.IEqualityComparer`1")
                    fail("unsupported dictionary constructor");
                const auto comparer = args[next++];
                if (comparer != Value::ref()) {
                    if (owner.content.kind != String) fail("string comparer on non-string dictionary");
                    dict.folded = object(comparer,Item::StringComparer).version != 0;
                }
            }
            if (next != args.size()) fail("invalid dictionary constructor");
            return {};
        }
        if (name == "get_Count" && args.size() == 1) return Value::i4(dict.buckets.size());
        if (name == "GetEnumerator" && args.size() == 1) return collection_enumerator(self,m.signature.result);
        if (name == "Clear" && args.size() == 1) {
            slots.clear();
            dict.buckets.clear();
            dict.free.clear();
            ++owner.version;
            return {};
        }
        if (name == "ContainsValue" && args.size() == 2) {
            for (std::size_t i = 0; i < slots.size(); i += 2)
                if (slots[i] != Value::ref() && equal_values(slots[i+1],args[1])) return Value::i4(1);
            return Value::i4(0);
        }
        if (args.size() < 2) fail("unsupported dictionary member " + name);
        const auto key = args[1];
        const auto hash = dictionary_hash(key,dict.folded);
        auto [it,end] = dict.buckets.equal_range(hash);
        for (; it != end; ++it) {
            const auto candidate = slots[it->second];
            if (dict.folded ? mapped_case(string_view(candidate),true) == mapped_case(string_view(key),true)
                            : equal_values(candidate,key)) break;
        }
        const bool found = it != end;
        if (name == "ContainsKey" && args.size() == 2) return Value::i4(found);
        if (name == "get_Item" && args.size() == 2) {
            if (!found) fault("System.Collections.Generic.KeyNotFoundException","missing dictionary key");
            return copy(slots[it->second+1]);
        }
        if (name == "TryGetValue" && args.size() == 3) {
            assign(dereference(args[2]),found ? copy(slots[it->second+1]) : initial(dict.value));
            return Value::i4(found);
        }
        if (name == "Remove" && (args.size() == 2 || args.size() == 3)) {
            if (args.size() == 3)
                assign(dereference(args[2]),found ? copy(slots[it->second+1]) : initial(dict.value));
            if (found) {
                const auto index = it->second;
                dict.buckets.erase(it);
                dict.free.push_back(index);
                slots[index] = Value::ref();
                slots[index+1] = {};
                ++owner.version;
            }
            return Value::i4(found);
        }
        if (args.size() == 3 && (name == "Add" || name == "TryAdd" || name == "set_Item")) {
            if (found) {
                if (name == "Add") fault("System.ArgumentException","duplicate dictionary key");
                if (name == "TryAdd") return Value::i4(0);
                slots[it->second+1] = checked_element(dict.value,args[2]);
            } else {
                if (dict.free.empty() && slots.size() == 2*owner.capacity)
                    dictionary_reserve(self,owner.capacity ? owner.capacity*2 : 4);
                const auto stored_key = checked_element(owner.content,key);
                const auto stored_value = checked_element(dict.value,args[2]);
                Word index{};
                if (dict.free.empty()) {
                    index = static_cast<Word>(slots.size());
                    slots.push_back(stored_key);
                    slots.push_back(stored_value);
                } else {
                    index = dict.free.back();
                    dict.free.pop_back();
                    slots[index] = stored_key;
                    slots[index+1] = stored_value;
                }
                dict.buckets.emplace(hash,index);
            }
            ++owner.version;
            return name == "TryAdd" ? Value::i4(1) : Value{};
        }
        fail("unsupported dictionary member " + name);
    }
