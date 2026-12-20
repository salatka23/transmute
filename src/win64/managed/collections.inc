// Included inside Machine so collection operations share CLI value copies,
// checked references, exception dispatch and the same garbage collector.
    static constexpr std::string_view list_name = "System.Collections.Generic.List`1";
    static constexpr std::string_view list_iterator = "System.Collections.Generic.List`1+Enumerator";

    bool iterator_type(const Metadata& image, Token token) const {
        return (token >> 24) == 1 && image.type_name(token) == list_iterator;
    }
    bool iterator_value(Value value) const {
        if (value.kind != Kind::Record || !value.shape || value.shape > classes_.size()) return false;
        const auto& type = classes_[value.shape-1];
        return iterator_type(*type.image,type.definition);
    }

    bool equal_values(Value a, Value b) {
        if (a == b) return true;
        if (a.kind != b.kind) return false;
        if (a.kind == Kind::Float) return a.real() == b.real() || (std::isnan(a.real()) && std::isnan(b.real()));
        if (a.kind == Kind::Ref && a.bits && b.bits) {
            const auto& left = object(a);
            const auto& right = object(b);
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

    // Enumerator is a mutable value type. Its list and Current fields are
    // normal traced slots, including while suspended inside a foreach body.
    enum IteratorSlot : Word { Source, Index, Version, Current };
    Value list_enumerator(Value self, Type result) {
        auto iterator = initial(result);
        const auto backing = storage(iterator);
        auto& fields = object(backing).fields;
        auto& list = object(self,Item::List);
        heap_.grow(backing,4*64);
        fields[Source] = self;
        fields[Index] = Value::i4(0);
        fields[Version] = Value::i4(list.version);
        fields[Current] = initial(list.content);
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
        if (m.name == "get_Current") return copy(fields.at(Current));
        auto& list = object(fields.at(Source),Item::List);
        if (list.version != fields.at(Version).bits)
            fault("System.InvalidOperationException","collection was modified");
        if (m.name == "MoveNext") {
            auto& index = fields.at(Index);
            if (index.bits < list.elements.size()) {
                assign(fields.at(Current),copy(list.elements[index.bits++]));
                return Value::i4(1);
            }
            assign(fields.at(Current),initial(list.content));
            return Value::i4(0);
        }
        fail("unsupported collection enumerator member " + m.name);
    }

    Value list_api(const Method& m, std::span<const Value> args, const Context& context) {
        if (!m.signature.instance || args.empty() || context.owner.size() != 1) fail("invalid generic list method");
        const auto self = args[0];
        auto& list = object(self,Item::List);
        if (!assemblies_.same(list.content,context.owner[0])) fail("invalid generic list receiver");
        auto& values = list.elements;
        const auto& name = m.name;
        auto index = [&](Value argument, bool allow_end = false) -> std::size_t {
            const auto n = static_cast<Va>(argument.integer());
            if (n > values.size() || (!allow_end && n == values.size()))
                fault("System.ArgumentOutOfRangeException","invalid list index");
            return n;
        };
        auto checked = [&](Value value) {
            if (reference_type(list.content)) {
                if (!matches(value,list.content)) fault("System.InvalidCastException","incompatible list element");
            } else {
                const auto expected = initial(list.content);
                if (value.kind != expected.kind || value.shape != expected.shape) fail("invalid list element type");
            }
            return copy(value);
        };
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
            for (std::size_t i = 0; i < count; ++i) values.push_back(checked(source.elements[i]));
            ++list.version;
            return {};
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
            return {};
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
        if (name == "GetEnumerator" && args.size() == 1) return list_enumerator(self,m.signature.result);
        if (args.size() == 1 && (name == "Sort" || name == "Reverse" || name == "Clear")) {
            if (name == "Clear") values.clear();
            else if (name == "Reverse") std::ranges::reverse(values);
            else sort_numbers(values,list.content.kind);
            ++list.version;
            return {};
        }
        fail("unsupported generic list member " + name);
    }
