// Included inside Machine so collection operations share CLI value copies,
// checked references, exception dispatch and the same garbage collector.
    static constexpr std::string_view list_name = "System.Collections.Generic.List`1";
    static constexpr std::string_view list_iterator = "System.Collections.Generic.List`1+Enumerator";

    static constexpr std::string_view array_list_name = "System.Collections.ArrayList";
    static constexpr Token array_list_tag = 1;
    static bool array_list_type(std::string_view name) {
        return name == array_list_name || name == "System.Collections.IList" || name == "System.Collections.ICollection";
    }

    bool iterator_type(const Metadata& image, Token token) const {
        if ((token >> 24) != 1) return false;
        const auto name = image.type_name(token);
        return name == list_iterator || name == dictionary_iterator;
    }
    bool iterator_value(Value value) const {
        if (value.kind != Kind::Record || !value.shape || value.shape > classes_.size()) return false;
        const auto& type = classes_[value.shape-1];
        return iterator_type(*type.image,type.definition);
    }

    Value checked_element(Type type, Value value) {
        if (reference_type(type)) {
            if (!matches(value,type)) fault("System.InvalidCastException","incompatible collection element");
        } else {
            const auto expected = initial(type);
            if (value.kind != expected.kind || value.shape != expected.shape) fail("invalid collection element type");
        }
        return copy(value);
    }

    bool equal_values(Value a, Value b) {
        if (a == b) return true;
        if (a.kind != b.kind) return false;
        if (a.kind == Kind::Float) return a.real() == b.real() || (std::isnan(a.real()) && std::isnan(b.real()));
        if (a.kind == Kind::Ref && a.bits && b.bits) {
            const auto& left = object(a);
            const auto& right = object(b);
            if (left.tag == Item::Box && right.tag == Item::Box && assemblies_.same(left.content,right.content))
                return equal_values(left.elements.at(0),right.elements.at(0));
            return left.tag == Item::Text && right.tag == Item::Text && left.text == right.text;
        }
        if (a.kind == Kind::Record) fail("unsupported managed value equality");
        return false;
    }

    void list_reserve(Value self, std::size_t count, bool exact = false) {
        auto& values = object(self,Item::List).elements;
        const auto old = values.capacity();
        if (count <= old) return;
        constexpr auto max = Heap::limit / sizeof(Value);
        if (count > max) fail("managed collection limit");
        if (!exact) count = std::min<std::size_t>(max,std::max(count,old ? old*2 : 4));
        const auto bytes = (count-old)*sizeof(Value);
        if (heap_.due(bytes)) heap_.collect();
        heap_.grow(self,bytes);
        values.reserve(count);
    }

    // Enumerator is a mutable value type. Its source and Current fields are
    // normal traced slots, including while suspended inside a foreach body.
    enum IteratorSlot : Word { Source, Index, Version, Current, Secondary };
    Value collection_enumerator(Value self, Type result) {
        auto iterator = initial(result);
        const auto backing = storage(iterator);
        auto& fields = object(backing).fields;
        const auto& source = object(self);
        heap_.grow(backing,source.dictionary ? 5*64 : 4*64);
        fields[Source] = self;
        fields[Index] = Value::i4(0);
        fields[Version] = Value::i4(source.version);
        fields[Current] = initial(source.content);
        if (source.dictionary) fields[Secondary] = initial(source.dictionary->value);
        return iterator;
    }
    Value iterator_api(const Method& m, std::span<const Value> args) {
        if (!m.signature.instance || args.size() != 1 || !args.front().address())
            fail("invalid collection enumerator call");
        auto& iterator = dereference(args.front());
        if (!iterator_value(iterator)) fail("invalid collection enumerator");
        if (m.name == "Dispose") return {};
        auto& fields = object(storage(iterator)).fields;
        if (!fields.contains(Source)) fault("System.NullReferenceException","uninitialized enumerator");
        const auto& source = object(fields.at(Source));
        if (m.name == "get_Current") {
            if (!source.dictionary) return copy(fields.at(Current));
            return make_pair(m.signature.result,fields.at(Current),fields.at(Secondary));
        }
        if (source.version != fields.at(Version).bits)
            fault("System.InvalidOperationException","collection was modified");
        if (m.name == "MoveNext") {
            auto& index = fields.at(Index);
            while (index.bits < source.elements.size()) {
                const auto first = source.elements[index.bits++];
                if (source.dictionary) {
                    const auto second = source.elements.at(index.bits++);
                    if (first == Value::ref()) continue; // removed slot
                    assign(fields.at(Secondary),copy(second));
                }
                assign(fields.at(Current),copy(first));
                return Value::i4(1);
            }
            assign(fields.at(Current),initial(source.content));
            if (source.dictionary) assign(fields.at(Secondary),initial(source.dictionary->value));
            return Value::i4(0);
        }
        fail("unsupported collection enumerator member " + m.name);
    }

    Value list_api(const Method& m, std::span<const Value> args, const Context& context) {
        if (!m.signature.instance || args.empty()) fail("invalid list method");
        const auto self = args[0];
        auto& list = object(self,Item::List);
        const bool legacy = list.type == array_list_tag;
        if (legacy) {
            if (!array_list_type(m.type)) fail("incompatible ArrayList receiver");
        } else if (context.owner.size() != 1 || !assemblies_.same(list.content,context.owner[0]))
            fail("invalid generic list receiver");
        auto& values = list.elements;
        const auto& name = m.name;
        auto index = [&](Value argument, bool allow_end = false) -> std::size_t {
            const auto n = static_cast<Va>(argument.integer());
            if (n > values.size() || (!allow_end && n == values.size()))
                fault("System.ArgumentOutOfRangeException","invalid list index");
            return n;
        };
        auto checked = [&](Value value) { return checked_element(list.content,value); };
        if (name == ".ctor" && args.size() == 1) return {};
        if (name == ".ctor" && args.size() == 2 && m.signature.args[0].kind == I4) {
            const auto capacity = args[1].integer();
            if (capacity < 0) fault("System.ArgumentOutOfRangeException","negative list capacity");
            list_reserve(self,capacity,true);
            return {};
        }
        if ((name == ".ctor" || name == "AddRange") && args.size() == 2) {
            if (!args[1].bits) fault("System.ArgumentNullException","null collection");
            const auto& source = object(args[1]);
            if (source.tag != Item::Sequence && source.tag != Item::List)
                fail("unsupported collection source");
            const auto count = source.elements.size(); // self-add takes a snapshot of the original length
            list_reserve(self,values.size()+count,name == ".ctor");
            for (std::size_t i = 0; i < count; ++i) {
                const auto element = source.elements[i];
                values.push_back(legacy ? reflection_box(element,source.content) : checked(element));
            }
            ++list.version;
            return {};
        }
        if (legacy && args.size() == 1) {
            if (name == "get_IsFixedSize" || name == "get_IsReadOnly" || name == "get_IsSynchronized")
                return Value::i4(0);
            if (name == "get_SyncRoot") return self;
            if (name == "GetEnumerator") return cursor(self);
            if (name == "Clone") {
                const auto ref = allocate(Item::List,array_list_tag);
                heap_.grow(ref,values.size()*sizeof(Value));
                object(ref).content = {Object};
                object(ref).elements = values; // shallow copy of object references
                return ref;
            }
        }
        if (legacy && name == "ToArray" && args.size() == 2) {
            const auto result = sequence(values.size(),reflected_type(args[1]));
            array_copy(list,0,object(result),0,values.size());
            return result;
        }
        if (name == "get_Count" && args.size() == 1) return Value::i4(values.size());
        if (name == "get_Capacity" && args.size() == 1) return Value::i4(values.capacity());
        if (name == "get_Item" && args.size() == 2) return copy(values[index(args[1])]);
        if (name == "set_Item" && args.size() == 3) {
            values[index(args[1])] = checked(args[2]);
            ++list.version;
            return {};
        }
        if ((name == "Insert" && args.size() == 3) || (name == "Add" && args.size() == 2)) {
            const auto pos = name == "Add" ? values.size() : index(args[1],true);
            list_reserve(self,values.size()+1);
            values.insert(values.begin()+pos,checked(args.back()));
            ++list.version;
            return legacy && name == "Add" ? Value::i4(pos) : Value{};
        }
        if (name == "RemoveAt" && args.size() == 2) {
            values.erase(values.begin()+index(args[1]));
            ++list.version;
            return {};
        }
        if ((name == "IndexOf" || name == "Contains" || name == "Remove") && args.size() == 2) {
            const auto found = std::ranges::find_if(values,[&](Value v) { return equal_values(v,args[1]); });
            if (name == "IndexOf") return Value::i4(found == values.end() ? UINT32_MAX : found-values.begin());
            if (found == values.end()) return Value::i4(0);
            if (name == "Remove") {
                values.erase(found);
                ++list.version;
            }
            return Value::i4(1);
        }
        if (name == "CopyTo" && (args.size() == 2 || args.size() == 3 || args.size() == 5)) {
            const bool range = args.size() == 5;
            auto& target = require_array(args[range ? 2 : 1]);
            array_copy(list,range ? nonnegative(args[1]) : 0,target,
                       args.size() == 2 ? 0 : nonnegative(args[range ? 3 : 2]),
                       range ? nonnegative(args[4]) : values.size());
            return {};
        }
        if (name == "ToArray" && args.size() == 1) {
            const auto result = sequence(values.size(),list.content);
            auto& array = object(result).elements;
            for (std::size_t i = 0; i < values.size(); ++i) array[i] = copy(values[i]);
            return result;
        }
        if (name == "GetEnumerator" && args.size() == 1) return collection_enumerator(self,m.signature.result);
        if (args.size() == 1 && (name == "Sort" || name == "Reverse" || name == "Clear")) {
            if (name == "Clear") values.clear();
            else if (name == "Reverse") std::ranges::reverse(values);
            else sort_numbers(values,list.content.kind);
            ++list.version;
            return {};
        }
        fail("unsupported list member " + name);
    }
