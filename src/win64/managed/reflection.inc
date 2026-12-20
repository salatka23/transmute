// RuntimeType, Assembly and member objects carry validated CLI identities.
// Interning their handles gives stable reference equality across ldtoken,
// GetType and metadata lookup without exposing an address to guest code.
    static bool reflection_type(std::string_view type) {
        return type == "System.Type" || type == "System.Activator" || type == "System.Reflection.Assembly" ||
               type == "System.Reflection.MemberInfo" || type == "System.Reflection.MethodBase" ||
               type == "System.Reflection.MethodInfo" || type == "System.Reflection.FieldInfo";
    }
    static bool reflection_receiver(Item::Tag tag, std::string_view type) {
        if (tag == Item::AssemblyInfo) return type == "System.Reflection.Assembly";
        if (tag != Item::RuntimeType && tag != Item::ReflectedMethod && tag != Item::ReflectedField) return false;
        if (type == "System.Reflection.MemberInfo") return true;
        if (tag == Item::RuntimeType) return type == "System.Type";
        if (tag == Item::ReflectedField) return type == "System.Reflection.FieldInfo";
        return type == "System.Reflection.MethodInfo" || type == "System.Reflection.MethodBase";
    }
    Value reflected(Type owner, Token token, Item::Tag tag) {
        const auto key = std::pair{owner,token};
        if (const auto found = reflection_.find(key); found != reflection_.end()) return found->second;
        heap_.keep(96);
        const auto ref = allocate(tag,token);
        object(ref).content = owner;
        reflection_.emplace(key,ref);
        return ref;
    }
    Value type_object(Type type) {
        type = assemblies_.definition(type);
        if ((type.kind == Class || type.kind == ValueType) && (type.token >> 24) == 1) {
            const auto code = primitive(type.image->type_name(type.token));
            if (code != Class) type = {code};
        }
        return reflected(type,0,Item::RuntimeType);
    }
    Value assembly_object(const Metadata* image) {
        return reflected({Class,0,0,image},0x20000001,Item::AssemblyInfo);
    }
    Type reflected_type(Value value) {
        if (value == Value::ref()) fault("System.ArgumentNullException","null type");
        return object(value,Item::RuntimeType).content;
    }
    Type runtime_type(Value value) {
        const auto& item = object(value);
        if (item.tag == Item::Text) return {String};
        if (item.tag == Item::Instance || item.tag == Item::Delegate) return classes_.at(item.type-1).type();
        if (item.tag == Item::Box) return item.content;
        if (item.tag == Item::Sequence)
            return {Vector,item.content.kind,item.content.token,item.content.image};
        fail("unsupported managed runtime type");
    }
    static Type element_type(Type type) { return {type.element,0,type.token,type.image}; }
    static std::string reflected_name(Type type) {
        constexpr std::string_view scalar[]{"","Void","Boolean","Char","SByte","Byte","Int16","UInt16",
            "Int32","UInt32","Int64","UInt64","Single","Double","String"};
        if (type.kind >= Void && type.kind <= String) return "System."+std::string(scalar[type.kind]);
        if (type.kind == Object) return "System.Object";
        if (type.kind == NativeInt || type.kind == NativeUInt)
            return type.kind == NativeInt ? "System.IntPtr" : "System.UIntPtr";
        if (type.kind == Vector) return reflected_name(element_type(type))+"[]";
        if (type.kind == ByRef) return reflected_name(element_type(type))+"&";
        if ((type.kind == Class || type.kind == ValueType) && type.image)
            return type.image->type_name(type.token);
        fail("unsupported reflected type name");
    }
    Value lookup_type(const Metadata* image, Value name, bool required, bool core) {
        const auto qualified = narrow(string_view(name));
        const auto wire = std::string_view(qualified);
        const auto array = wire.ends_with("[]");
        const auto simple = wire.substr(0,wire.size()-(array ? 2 : 0));
        auto publish = [&](Type found) {
            return type_object(array ? Type{Vector,found.kind,found.token,found.image} : found);
        };
        if (image) {
            for (Word i = 2; i <= image->count(2); ++i) {
                const Token token = 0x02000000 | i;
                if (image->type_name(token) == simple) return publish(resolve_type(*image,token,{}));
            }
        }
        if (core || !image) {
            const Byte code = simple == "System.Void" ? Byte{Void} : primitive(simple);
            if (code != Class) return publish({code});
        }
        if (required) fault("System.TypeLoadException","managed type not found");
        return Value::ref();
    }
    bool type_assignable(Type target, Type actual) {
        if (assemblies_.same(target,actual)) return true;
        if (target.kind == Object) return actual.kind != Void;
        if (target.kind == Vector && actual.kind == Vector && reference_type(element_type(actual)))
            return type_assignable(element_type(target),element_type(actual));
        return target.kind == Class && actual.kind == Class && assemblies_.assignable(actual,target);
    }
    static Type reflected_field_type(const Metadata& image, Token token) {
        Reader data{image.blob(image.cell(4,token&0xffffff,2))};
        if (data.byte() != 6) fail("invalid reflected field signature");
        return image.type(data);
    }
    Value member_by_name(Type owner, Value name, bool field, std::span<const Value> parameter_list) {
        const auto symbol = narrow(string_view(name));
        const Item* types = parameter_list.empty() ? nullptr : &require_array(parameter_list.front());
        if (symbol == ".ctor" || symbol == ".cctor") return Value::ref();
        for (unsigned depth = 0; owner.image && (owner.token>>24) == 2; ++depth) {
            if (depth >= 128) fail("reflection inheritance depth limit");
            const auto& image = *owner.image;
            const auto [start,end] = image.members(owner.token,field);
            Token result{};
            for (Word rid = start; rid < end; ++rid) {
                const auto table = field ? 4u : 6u;
                const auto flags = image.cell(table,rid,field ? 0 : 2);
                if ((flags & 7) != 6 || (depth && (flags & 16))) continue;
                if (image.string(image.cell(table,rid,field ? 1 : 3)) != symbol) continue;
                const Token token = (table<<24)|rid;
                if (types) {
                    const auto& params = image.method(token).signature.args;
                    if (params.size() != types->elements.size()) continue;
                    bool match = true;
                    for (std::size_t i = 0; i < params.size(); ++i)
                        match &= assemblies_.same(params[i],reflected_type(types->elements[i]));
                    if (!match) continue;
                }
                if (result) fault("System.Reflection.AmbiguousMatchException","ambiguous public member");
                result = token;
            }
            if (result) return reflected(owner,result,field ? Item::ReflectedField : Item::ReflectedMethod);
            const auto base = image.base(owner.token);
            if (!base) break;
            owner = resolve_type(image,base,{});
        }
        return Value::ref();
    }
    Value reflection_box(Value value, Type type) {
        if (type.kind == Void) return Value::ref();
        return reference_type(type) ? value : array_cast(value,type,{Object});
    }
    Value reflection_argument(Value value, Type type) {
        if (type.kind == Pointer || type.kind == ByRef) fail("unsupported reflected pointer parameter");
        if (reference_type(type)) {
            if (!matches(value,type)) fault("System.ArgumentException","incompatible reflection argument");
            return value;
        }
        if (value == Value::ref()) return initial(type);
        const auto& box = object(value);
        if (box.tag != Item::Box || box.elements.size() != 1)
            fault("System.ArgumentException","expected boxed value");
        if (assemblies_.same(box.content,type)) return copy(box.elements[0]);
        if (widening(box.content.kind,type.kind)) return array_cast(box.elements[0],box.content,type);
        fault("System.ArgumentException","incompatible boxed value");
    }
    Value reflection_call(const Method& target, std::vector<Value> params, unsigned depth) {
        // Reflection catches only exceptions from the target. Argument,
        // lookup and receiver errors escape before crossing this boundary.
        try {
            SearchScope scope(*this);
            return call(target,std::move(params),depth+1);
        } catch (const Raised& cause) {
            const auto wrapper = exception("System.Reflection.TargetInvocationException","invoked method threw");
            object(wrapper).inner = cause.object;
            throw Signal{wrapper,{},{}};
        }
    }
    Value activate(Type type, unsigned depth) {
        if (!reference_type(type) && type.kind != Void) return reflection_box(initial(type),type);
        if (type.kind == Class && type.image && (type.token>>24) == 2) {
            const auto& image = *type.image;
            if (image.cell(2,type.token&0xffffff,0)&0x80)
                fault("System.MemberAccessException","cannot instantiate an abstract type");
            const auto [start,end] = image.members(type.token,false);
            for (Word rid = start; rid < end; ++rid) {
                if ((image.cell(6,rid,2)&7) != 6 || image.string(image.cell(6,rid,3)) != ".ctor") continue;
                const auto& ctor = image.method(0x06000000|rid);
                if (!ctor.signature.instance || !ctor.signature.args.empty()) continue;
                const auto self = allocate(Item::Instance,class_id(image,type.token,{}));
                reflection_call(ctor,{self},depth);
                return self;
            }
        }
        fault("System.MissingMethodException","missing public default constructor");
    }
    Value reflected_member(const Item& member, const std::string& name, std::span<const Value> args,
                           unsigned depth) {
        const auto owner = member.content;
        const auto token = member.type;
        const auto& image = *owner.image;
        const auto field = member.tag == Item::ReflectedField;
        const auto table = field ? 4u : 6u;
        const auto rid = token&0xffffff;
        const auto flags = image.cell(table,rid,field ? 0 : 2);
        const auto shared = (flags&16) != 0;
        if (name == "get_Name") return text(widen(image.string(image.cell(table,rid,field ? 1 : 3))));
        if (name == "get_DeclaringType") return type_object(owner);
        if (name == "get_IsStatic") return Value::i4(shared);
        if (name == "get_IsPublic") return Value::i4((flags&7) == 6);
        if (name == "get_MetadataToken") return Value::i4(token);
        auto receiver = [&] {
            if (shared) return Value::ref();
            if (args.size() < 2 || !args[1].bits || !matches(args[1],owner))
                fault("System.Reflection.TargetException","incompatible reflection receiver");
            return args[1];
        };
        if (field) {
            const auto type = reflected_field_type(image,token);
            if (name == "get_FieldType") return type_object(type);
            if ((name == "GetValue" && args.size() == 2) || (name == "SetValue" && args.size() == 3)) {
                if (flags & 0x40) fail("literal field reflection unsupported");
                const auto address = field_address(image,token,shared,receiver(),depth,{});
                auto& slot = dereference(address);
                if (name == "GetValue") return reflection_box(slot,type);
                if (flags & 0x20) fault("System.FieldAccessException","read-only field");
                assign(slot,reflection_argument(args[2],type));
                return {};
            }
        } else {
            const auto& target = image.method(token);
            if (name == "get_ReturnType") return type_object(target.signature.result);
            if (name == "Invoke" && args.size() == 3) {
                if (target.signature.arity || image.arity(target.owner))
                    fault("System.InvalidOperationException","unbound generic method");
                const auto self = receiver();
                std::span<const Value> supplied;
                if (args[2] != Value::ref()) supplied = require_array(args[2]).elements;
                if (supplied.size() != target.signature.args.size())
                    fault("System.Reflection.TargetParameterCountException","wrong argument count");
                std::vector<Value> actual;
                if (!shared) actual.push_back(self);
                for (std::size_t i = 0; i < supplied.size(); ++i)
                    actual.push_back(reflection_argument(supplied[i],target.signature.args[i]));
                Context context;
                const auto& invoke = (flags & 0x40) ? virtual_method(target,self,context) : target;
                return reflection_box(reflection_call(invoke,std::move(actual),depth),target.signature.result);
            }
        }
        fail("unsupported reflected member operation " + name);
    }
    Value reflection_api(const Method& m, std::span<const Value> args, unsigned depth) {
        const auto& name = m.name;
        if (!m.signature.instance) {
            if (args.size() == 2 && (name == "op_Equality" || name == "op_Inequality"))
                return Value::i4((args[0] == args[1]) != (name == "op_Inequality"));
            if (m.type == "System.Type") {
                if (name == "GetTypeFromHandle" && args.size() == 1) {
                    if (args[0].kind != Kind::Handle || args[0].shape != 1) fail("invalid runtime type handle");
                    if (args[0].bits) object(Value::ref(args[0].bits),Item::RuntimeType);
                    return Value::ref(args[0].bits);
                }
                if (name == "GetType" && (args.size() == 1 || args.size() == 2))
                    return lookup_type(m.image,args[0],args.size() == 2 && args[1].integer(),true);
            }
            if (m.type == "System.Reflection.Assembly" && args.empty()) {
                if (name == "GetExecutingAssembly") return assembly_object(m.image);
                if (name == "GetEntryAssembly") return assembly_object(&program_);
            }
            if (m.type == "System.Activator" && name == "CreateInstance" && args.size() == 1)
                return activate(reflected_type(args.front()),depth);
            fail("unsupported static reflection member " + name);
        }
        if (args.empty()) fail("missing reflection receiver");
        if (m.type == "System.Object" && name == "GetType") return type_object(runtime_type(args[0]));
        const auto& item = object(args[0]);
        if (!reflection_receiver(item.tag,m.type)) fail("incompatible reflection receiver");
        if (item.tag == Item::ReflectedField || item.tag == Item::ReflectedMethod)
            return reflected_member(item,name,args,depth);
        if (item.tag == Item::AssemblyInfo) {
            if (name == "GetType" && (args.size() == 2 || args.size() == 3))
                return lookup_type(item.content.image,args[1],args.size() == 3 && args[2].integer(),false);
            fail("unsupported assembly member " + name);
        }
        const auto type = item.content;
        if (name == "get_Name" || name == "get_FullName" || name == "get_Namespace" || name == "ToString") {
            const auto full = reflected_name(type);
            if (name == "get_Name") return text(widen(full.substr(full.find_last_of(".+")+1)));
            if (name == "get_Namespace") {
                const auto dot = full.rfind('.');
                return dot == full.npos ? Value::ref() : text(widen(full.substr(0,dot)));
            }
            return text(widen(full));
        }
        if (name == "get_Assembly") return assembly_object((type.token>>24) == 2 ? type.image : nullptr);
        if (name == "get_TypeHandle") return {args[0].bits,Kind::Handle,1};
        if (name == "get_IsArray") return Value::i4(type.kind == Vector);
        if (name == "get_IsEnum") return Value::i4(enumeration(type) != nullptr);
        if (name == "get_IsValueType") return Value::i4(!reference_type(type));
        if (name == "get_IsPrimitive")
            return Value::i4((type.kind >= Boolean && type.kind <= R8) || type.kind == NativeInt || type.kind == NativeUInt);
        const bool interface = type.kind == Class && (type.token>>24) == 2 &&
                               (type.image->cell(2,type.token&0xffffff,0)&0x20);
        if (name == "get_IsInterface") return Value::i4(interface);
        if (name == "get_IsClass") return Value::i4(!interface && reference_type(type));
        if (name == "GetElementType") return type.element ? type_object(element_type(type)) : Value::ref();
        if (name == "IsAssignableFrom" && args.size() == 2)
            return Value::i4(args[1].bits && type_assignable(type,reflected_type(args[1])));
        if (name == "IsInstanceOfType" && args.size() == 2)
            return Value::i4(args[1].bits && matches(args[1],type));
        if (name == "GetField" && args.size() == 2) return member_by_name(type,args[1],true,{});
        if (name == "GetMethod" && (args.size() == 2 || (args.size() == 3 && m.signature.args[1].kind == Vector)))
            return member_by_name(type,args[1],false,args.subspan(2));
        fail("unsupported type member " + name);
    }
