// LINQ operators retain their source and delegate. Each enumeration has a
// separate cursor and obtains its upstream cursor only on demand. All links
// are ordinary traced references, including during calls back into CIL.
    enum class Query : Token { Empty, Range, Repeat, Where, Select, Skip, Take, Concat };
    static constexpr std::string_view enumerable_type = "System.Collections.Generic.IEnumerable`1";
    static constexpr std::string_view cursor_type = "System.Collections.Generic.IEnumerator`1";

    Type enumerable_content(Value source) {
        if (source == Value::ref()) fault("System.ArgumentNullException","null sequence");
        const auto& item = object(source);
        if (item.tag == Item::Text) return {Char};
        if (item.tag != Item::Sequence && item.tag != Item::List && item.tag != Item::Query)
            fail("unsupported managed enumerable source");
        return item.content;
    }
    Value query(Query op, Type type, std::span<const Value> args) {
        const auto result = allocate(Item::Query,static_cast<Token>(op));
        heap_.grow(result,args.size()*sizeof(Value));
        auto& item = object(result);
        item.content = assemblies_.definition(type);
        item.elements.assign(args.begin(),args.end());
        return result;
    }
    // A delegate's closed Func type validates the callback before any
    // element is pulled. Indexed overloads add a signed Int32 parameter.
    unsigned query_arity(Value callback) {
        if (callback == Value::ref()) fault("System.ArgumentNullException","null LINQ function");
        const auto& type = classes_.at(object(callback,Item::Delegate).type-1);
        const auto name = type.image->type_name(type.definition);
        if (name == "System.Func`2" && type.arguments.size() == 2) return 1;
        if (name == "System.Func`3" && type.arguments.size() == 3 && type.arguments[1].kind == I4) return 2;
        fail("unsupported LINQ function type");
    }
    void query_function(Value callback, Type input, Type output, bool indexed) {
        if (query_arity(callback) == 2 && !indexed) fail("unexpected indexed LINQ callback");
        const auto& types = classes_.at(object(callback).type-1).arguments;
        if (!assemblies_.same(input,types.front()) || !assemblies_.same(output,types.back()))
            fail("incompatible LINQ callback signature");
    }
    Value query_invoke(Value callback, Value input, Word index, unsigned depth) {
        const Value actual[]{input,Value::i4(index)};
        return delegate_targets(object(callback,Item::Delegate),{actual,query_arity(callback)},depth);
    }
    Value cursor(Value source) {
        const auto type = enumerable_content(source);
        const auto ref = allocate(Item::Cursor);
        heap_.grow(ref,sizeof(CursorState)+2*sizeof(Value));
        auto& item = object(ref);
        item.content = type;
        item.inner = source;
        if (object(source).tag == Item::List && object(source).type == array_list_tag)
            item.type = array_list_tag;
        item.cursor = std::make_unique<CursorState>();
        item.cursor->version = object(source).version;
        item.elements = {initial(type),Value::ref()}; // current and upstream cursor
        return ref;
    }
    void finish_cursor(Item& item) {
        item.cursor->done = true;
        // The non-generic ArrayList enumerator can Reset after exhaustion.
        if (item.type != array_list_tag) item.inner = Value::ref();
        item.elements[1] = Value::ref();
        item.elements[0] = initial(item.content);
    }
    bool advance(Value ref, unsigned depth) {
        if (depth >= 256) fail("managed enumeration depth limit");
        // Even a pipeline with no user lambda can do substantial work in
        // one IL instruction. Bound that work without inflating IL counts.
        if (++query_steps_ > (1u << 26)) fail("managed enumeration work limit");
        if (!(query_steps_ & 1023)) progress();
        auto& item = object(ref,Item::Cursor);
        auto& state = *item.cursor;
        if (item.type == array_list_tag && object(item.inner).version != state.version)
            fault("System.InvalidOperationException","collection was modified");
        if (state.done) return false;
        if (state.active) fault("System.InvalidOperationException","recursive enumerator advance");
        struct Active {
            bool& flag;
            explicit Active(bool& b) : flag(b) { flag = true; }
            ~Active() { flag = false; }
        } active(state.active);
        auto& current = item.elements[0];
        const auto& source = object(item.inner);
        if (source.tag == Item::List || source.tag == Item::Sequence) {
            if (source.tag == Item::List && source.version != state.version)
                fault("System.InvalidOperationException","collection was modified");
            if (state.index < source.elements.size()) {
                current = copy(source.elements[state.index++]);
                return true;
            }
        } else if (source.tag == Item::Text) {
            if (state.index < source.text.size()) {
                current = Value::i4(source.text[state.index++]);
                return true;
            }
        } else if (source.tag == Item::Query) {
            const auto op = static_cast<Query>(source.type);
            const auto& params = source.elements;
            if (op == Query::Range || op == Query::Repeat) {
                if (state.index < params[1].bits) {
                    current = op == Query::Range ? Value::i4(params[0].bits+state.index) : copy(params[0]);
                    ++state.index;
                    return true;
                }
            } else if (op != Query::Empty) {
                auto& upstream = item.elements[1];
                if (!upstream.bits) upstream = cursor(params[0]);
                while (op != Query::Take || state.index < params[1].bits) {
                    if (!advance(upstream,depth+1)) {
                        if (op != Query::Concat || state.tail) break;
                        state.tail = true;
                        upstream = cursor(params[1]);
                        continue;
                    }
                    if (state.index == UINT32_MAX) fault("System.OverflowException","LINQ index overflow");
                    const auto index = state.index++;
                    if (op == Query::Skip && index < params[1].bits) continue;
                    const auto input = object(upstream,Item::Cursor).elements[0];
                    if (op == Query::Where && !query_invoke(params[1],input,index,depth).integer()) continue;
                    current = op == Query::Select ? query_invoke(params[1],input,index,depth) : copy(input);
                    return true;
                }
            }
        } else fail("invalid managed enumeration source");
        finish_cursor(item);
        return false;
    }
    Value cursor_api(const Method& m, std::span<const Value> args, unsigned depth) {
        if (!m.signature.instance || args.size() != 1) fail("invalid enumerable operation");
        if (m.name == "GetEnumerator") return cursor(args.front());
        auto& item = object(args.front(),Item::Cursor);
        if (m.name == "MoveNext") return Value::i4(advance(args.front(),depth));
        if (m.name == "Dispose") {
            if (item.cursor->active) fault("System.InvalidOperationException","active enumerator");
            finish_cursor(item);
            return {};
        }
        if (m.name == "Reset") {
            if (item.type != array_list_tag) fault("System.NotSupportedException","enumerator reset");
            if (item.cursor->version != object(item.inner).version)
                fault("System.InvalidOperationException","collection was modified");
            item.cursor->done = false;
            item.cursor->index = 0;
            item.elements[0] = Value::ref();
            return {};
        }
        if (m.name == "get_Current") {
            if (item.type == array_list_tag && (!item.cursor->index || item.cursor->done))
                fault("System.InvalidOperationException","enumerator has no current item");
            const auto value = copy(item.elements[0]);
            if (m.type != "System.Collections.IEnumerator" || value.kind == Kind::Ref) return value;
            const auto result = allocate(Item::Box);
            heap_.grow(result,sizeof(Value));
            object(result).content = item.content;
            object(result).elements.push_back(value);
            return result;
        }
        fail("unsupported enumerable member " + m.name);
    }

    static Value query_sum(Value total, Value next, Byte kind) {
        if (kind == R4 || kind == R8) return Value::fp(total.real()+next.real());
        if (kind != I4 && kind != I8) fail("unsupported LINQ sum type");
        const auto x = total.integer(), y = next.integer();
        const auto low = kind == I4 ? INT32_MIN : INT64_MIN;
        const auto high = kind == I4 ? INT32_MAX : INT64_MAX;
        if ((y < 0 && x < low-y) || (y > 0 && x > high-y))
            fault("System.OverflowException","LINQ sum overflow");
        return total.resized(static_cast<Va>(x+y));
    }
    Value linq_api(const Method& m, std::span<const Value> args, const Context& context, unsigned depth) {
        const auto& name = m.name;
        if (m.signature.instance) fail("unexpected LINQ receiver");
        if (name == "Empty" && args.empty() && context.method.size() == 1)
            return query(Query::Empty,context.method[0],args);
        if (args.size() == 2 && (name == "Range" || name == "Repeat")) {
            const auto count = args[1].integer();
            if (count < 0 || (name == "Range" && args[0].integer()+count-1 > INT32_MAX))
                fault("System.ArgumentOutOfRangeException","invalid sequence length");
            if (name == "Range") return query(Query::Range,{I4},args);
            if (context.method.size() != 1) fail("invalid Repeat type");
            return query(Query::Repeat,context.method[0],args);
        }
        if (args.empty() || args.size() > 2) fail("unsupported LINQ overload " + name);
        const auto source = args[0];
        const auto type = enumerable_content(source);
        if (!context.method.empty() && !assemblies_.same(type,context.method.front()))
            fail("invalid LINQ element type");
        if (args.size() == 2) {
            if (name == "Where" || name == "Select") {
                if (name == "Select" && context.method.size() != 2) fail("invalid Select result type");
                const auto output = name == "Where" ? Type{Boolean} : context.method[1];
                query_function(args[1],type,output,true);
                return name == "Where" ? query(Query::Where,type,args) : query(Query::Select,output,args);
            }
            if (name == "Skip" || name == "Take") {
                const Value params[]{source,Value::i4(std::max<std::int64_t>(0,args[1].integer()))};
                return query(name == "Skip" ? Query::Skip : Query::Take,type,params);
            }
            if (name == "Concat") {
                if (!assemblies_.same(type,enumerable_content(args[1]))) fail("inconsistent Concat types");
                return query(Query::Concat,type,args);
            }
        }

        const bool materialize = name == "ToArray" || name == "ToList";
        const bool counting = name == "Count" || name == "LongCount";
        const bool first = name == "First" || name == "FirstOrDefault";
        const bool last = name == "Last" || name == "LastOrDefault";
        const bool single = name == "Single" || name == "SingleOrDefault";
        const bool indexed = name == "ElementAt" || name == "ElementAtOrDefault";
        const bool contains = name == "Contains";
        const bool sum = name == "Sum";
        const bool test = name == "Any" || name == "All";
        if (!materialize && !counting && !first && !last && !single && !indexed && !contains && !sum && !test)
            fail("unsupported LINQ member " + name);
        if ((indexed || contains || name == "All") && args.size() != 2) fail("missing LINQ argument");
        if (materialize && args.size() != 1) fail("invalid LINQ collection overload");
        const bool callback = args.size() == 2 && !indexed && !contains;
        const auto result = sum ? m.signature.result : type;
        if (callback) query_function(args[1],type,sum ? result : Type{Boolean},false);
        if (indexed && args[1].integer() < 0) {
            if (name == "ElementAtOrDefault") return initial(type);
            fault("System.ArgumentOutOfRangeException","negative sequence index");
        }
        const auto enumerator = cursor(source);
        const auto list = materialize ? allocate(Item::List) : Value::ref();
        if (materialize) object(list).content = type;
        auto value = initial(result);
        Heap::Roots roots(heap_,[&] { heap_.trace(enumerator); heap_.trace(list); heap_.trace(value); });
        Va count{};
        while (advance(enumerator,depth)) {
            const auto input = object(enumerator).elements[0];
            const auto mapped = callback ? query_invoke(args[1],input,0,depth) : input;
            if (callback && !sum && !mapped.integer()) {
                if (name == "All") return Value::i4(0);
                continue;
            }
            if (name == "Any") return Value::i4(1);
            if (contains && equal_values(input,args[1])) return Value::i4(1);
            if (first || (indexed && count == args[1].bits)) return copy(input);
            if (single && count) fault("System.InvalidOperationException","more than one matching element");
            if (last || single) value = copy(input);
            if (sum) value = query_sum(value,mapped,result.kind);
            if (materialize) {
                list_reserve(list,count+1);
                object(list).elements.push_back(copy(input));
            }
            ++count;
        }
        if (test || contains) return Value::i4(name == "All");
        if (counting) return name == "LongCount" ? Value{count,Kind::Long} : Value::i4(count);
        if (sum) return result.kind == R4 ? convert(value,R4) : value;
        if (materialize) {
            if (name == "ToList") return list;
            const auto array = sequence(count,type);
            const auto& values = object(list).elements;
            std::copy(values.begin(),values.end(),object(array).elements.begin());
            return array;
        }
        if (indexed && name == "ElementAt") fault("System.ArgumentOutOfRangeException","sequence index too large");
        if (!count && !name.ends_with("OrDefault")) fault("System.InvalidOperationException","empty sequence");
        return value;
    }
