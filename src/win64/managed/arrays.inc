// These Machine services operate on typed CLI arrays. Logical byte offsets
// refer to guest little-endian lanes and never to the host Value layout.
    static unsigned primitive_size(Byte kind) {
        switch (kind) {
        case Boolean: case I1: case U1: return 1;
        case Char: case I2: case U2: return 2;
        case I4: case U4: case R4: return 4;
        case I8: case U8: case R8: case NativeInt: case NativeUInt: return 8;
        default: return 0;
        }
    }
    static Byte store_kind(Byte declared, Byte opcode) {
        // stelem.i1 and stind.i1 describe a storage width. Byte[] reads
        // through a generic API must see 255, not the signed extension.
        if (declared == opcode) return declared;
        if (integer_type(opcode) && (integer_type(declared) || declared == Char || declared == Boolean) &&
            primitive_size(opcode) == primitive_size(declared)) return declared;
        fail("incompatible array store width");
    }
    static Va lane_bits(Value value, Byte kind) {
        if (kind == R4) return std::bit_cast<Word>(static_cast<float>(value.real()));
        return value.bits;
    }
    static Value lane_value(Va bits, Byte kind) {
        if (kind == R4) return Value::fp(std::bit_cast<float>(static_cast<Word>(bits)));
        if (kind == R8) return {bits,Kind::Float};
        return convert({bits,Kind::Long},kind);
    }
    static Byte read_byte(const Item& array, Va offset, unsigned size) {
        if (array.packed) return (*array.packed)[offset];
        return static_cast<Byte>(lane_bits(array.elements[offset/size],array.content.kind) >> (8*(offset%size)));
    }
    static void write_byte(Item& array, Va offset, unsigned size, Byte value) {
        if (array.packed) {
            (*array.packed)[offset] = value;
            return;
        }
        auto& lane = array.elements[offset/size];
        const auto shift = 8*(offset%size);
        const auto bits = lane_bits(lane,array.content.kind);
        lane = lane_value((bits & ~(Va{255}<<shift)) | (Va{value}<<shift),array.content.kind);
    }
    Item& require_array(Value ref) {
        if (ref.kind == Kind::Ref && !ref.bits) fault("System.ArgumentNullException","null array");
        return object(ref,Item::Sequence);
    }
    std::vector<Byte>& byte_storage(Value ref) {
        auto& array = require_array(ref);
        if (!array.packed) fail("expected byte array");
        return *array.packed;
    }
    static void copy_bytes(const Item& source, Va start, Item& target, Va dest, Va count) {
        if (count) std::memmove(target.packed->data()+dest,source.packed->data()+start,count);
    }
    static Va nonnegative(Value index) {
        const auto number = index.integer();
        if (number < 0) fault("System.ArgumentOutOfRangeException","negative index or length");
        return number;
    }
    static void check_range(Va size, Va index, Va count) {
        if (index > size || count > size-index) fault("System.ArgumentException","array range exceeds length");
    }
    Value buffer_api(const Method& m, std::span<const Value> args) {
        if (args.empty() || m.signature.instance) fail("invalid Buffer operation");
        auto& source = require_array(args[0]);
        const auto width = primitive_size(source.content.kind);
        if (!width) fault("System.ArgumentException","Buffer requires primitive elements");
        const auto length = source.length()*width;
        if (m.name == "ByteLength" && args.size() == 1) return Value::i4(length);
        if ((m.name == "GetByte" && args.size() == 2) || (m.name == "SetByte" && args.size() == 3)) {
            const auto offset = nonnegative(args[1]);
            if (offset >= length) fault("System.ArgumentOutOfRangeException","invalid byte index");
            if (m.name == "GetByte") return Value::i4(read_byte(source,offset,width));
            write_byte(source,offset,width,static_cast<Byte>(args[2].integer()));
            return {};
        }
        if (m.name == "BlockCopy" && args.size() == 5) {
            auto& target = require_array(args[2]);
            const auto other = primitive_size(target.content.kind);
            if (!other) fault("System.ArgumentException","Buffer requires primitive elements");
            const auto a = nonnegative(args[1]), b = nonnegative(args[3]), n = nonnegative(args[4]);
            check_range(length,a,n);
            check_range(target.length()*other,b,n);
            if (source.packed && target.packed) {
                copy_bytes(source,a,target,b,n);
                return {};
            }
            const bool backwards = &source == &target && b > a;
            for (Va i = 0; i < n; ++i) {
                const auto j = backwards ? n-1-i : i;
                write_byte(target,b+j,other,read_byte(source,a+j,width));
            }
            return {};
        }
        fail("unsupported managed Buffer member " + m.name);
    }

    static bool widening(Byte from, Byte to) {
        if (from == R4) return to == R8;
        if (from == Char) from = U2;
        if (from < I1 || from > U8) return false;
        if (to == R4 || to == R8) return true;
        if (to < I1 || to > U8 || integer_bits(to) <= integer_bits(from)) return false;
        return is_unsigned(from) || !is_unsigned(to);
    }
    Value array_cast(Value value, Type from, Type to) {
        if (reference_type(from) && reference_type(to)) {
            if (!matches(value,to)) fault("System.InvalidCastException","incompatible array element");
            return value;
        }
        if (reference_type(from) && !reference_type(to)) {
            if (!value.bits || object(value).tag != Item::Box ||
                !assemblies_.same(object(value).content,to))
                fault("System.InvalidCastException","incompatible boxed array element");
            return copy(object(value).elements.at(0));
        }
        if (!reference_type(from) && to.kind == Object) {
            const auto box = allocate(Item::Box);
            object(box).content = from;
            heap_.grow(box,sizeof(Value));
            object(box).elements.push_back(copy(value));
            return box;
        }
        if (widening(from.kind,to.kind)) {
            if (is_unsigned(from.kind) || from.kind == Char) {
                if (to.kind == R4) return Value::fp(static_cast<float>(value.bits));
                if (to.kind == R8) return Value::fp(static_cast<double>(value.bits));
                value.kind = Kind::Long;
            }
            return convert(value,to.kind);
        }
        fault("System.ArrayTypeMismatchException","incompatible array types");
    }
    void array_copy(const Item& source, Va start, Item& target, Va dest, Va count, bool constrained = false) {
        check_range(source.length(),start,count);
        check_range(target.length(),dest,count);
        const bool same = assemblies_.same(source.content,target.content);
        if (constrained && !same && !(reference_type(source.content) && target.content.kind == Object))
            fault("System.ArrayTypeMismatchException","nontrivial constrained copy");
        if (source.packed && target.packed) return copy_bytes(source,start,target,dest,count);
        const bool backwards = &source == &target && dest > start;
        for (Va i = 0; i < count; ++i) {
            const auto j = backwards ? count-1-i : i;
            const auto value = source.get(start+j);
            array_assign(target,dest+j,same ? copy(value) : array_cast(value,source.content,target.content));
        }
    }
    static void sort_numbers(std::span<Value> values, Byte kind) {
        const bool floating = kind == R4 || kind == R8;
        if (!floating && !integer_type(kind) && kind != Char && kind != Boolean)
            fail("unsupported default comparison");
        const bool positive = is_unsigned(kind) || kind == Char || kind == Boolean;
        std::sort(values.begin(),values.end(),[&](Value a, Value b) {
            if (floating) {
                if (std::isnan(a.real())) return !std::isnan(b.real());
                return a.real() < b.real();
            }
            return positive ? a.bits < b.bits : a.integer() < b.integer();
        });
    }
    Value array_api(const Method& m, std::span<const Value> args, const Context& context) {
        const auto& name = m.name;
        if (name == "Empty" && args.empty() && context.method.size() == 1) {
            const auto t = assemblies_.definition(context.method[0]);
            if (!empty_arrays_.contains(t)) empty_arrays_[t] = sequence(0,t);
            return empty_arrays_.at(t);
        }
        if (name == "Resize" && args.size() == 2 && context.method.size() == 1) {
            auto& slot = dereference(args[0]);
            const auto size = nonnegative(args[1]);
            const auto type = assemblies_.definition(context.method[0]);
            if (slot.kind != Kind::Ref) fail("invalid Resize array");
            const auto* old = slot.bits ? &require_array(slot) : nullptr;
            if (old && old->length() == size) return {};
            const auto replacement = sequence(size,type);
            if (old) array_copy(*old,0,object(replacement),0,std::min<Va>(old->length(),size));
            slot = replacement;
            return {};
        }
        if (args.empty()) fail("invalid Array operation");
        auto& source = require_array(args[0]);
        auto& values = source.elements;
        const auto size = source.length();
        if (name == "Clone" && args.size() == 1) {
            const auto result = sequence(size,source.content);
            array_copy(source,0,object(result),0,size);
            return result;
        }
        if ((name == "Copy" || name == "ConstrainedCopy") && (args.size() == 3 || args.size() == 5)) {
            const bool indexed = args.size() == 5;
            auto& target = require_array(args[indexed ? 2 : 1]);
            array_copy(source,indexed ? nonnegative(args[1]) : 0,target,
                       indexed ? nonnegative(args[3]) : 0,nonnegative(args.back()),name == "ConstrainedCopy");
            return {};
        }
        if (name == "CopyTo" && args.size() == 3) {
            array_copy(source,0,require_array(args[1]),nonnegative(args[2]),size);
            return {};
        }
        if (name == "get_Rank" && args.size() == 1) return Value::i4(1);
        if (name == "get_Length" && args.size() == 1) return Value::i4(size);
        if (name == "get_LongLength" && args.size() == 1) return {size,Kind::Long};
        if ((name == "GetLength" || name == "GetLowerBound" || name == "GetUpperBound") && args.size() == 2) {
            if (args[1].integer()) fault("System.IndexOutOfRangeException","invalid array dimension");
            return Value::i4(name == "GetLength" ? size : name == "GetUpperBound" ? size-1 : 0);
        }
        if (name == "Clear" && (args.size() == 1 || args.size() == 3)) {
            const auto a = args.size() == 3 ? static_cast<Va>(args[1].integer()) : 0;
            const auto n = args.size() == 3 ? static_cast<Va>(args[2].integer()) : size;
            if (a > size || n > size-a) fault("System.IndexOutOfRangeException","invalid clear range");
            if (source.packed) std::fill_n(source.packed->begin()+a,n,Byte{});
            else for (Va i = a; i < a+n; ++i) assign(values[i],initial(source.content));
            return {};
        }
        if ((name == "Reverse" || name == "Sort") && (args.size() == 1 || args.size() == 3)) {
            const auto a = args.size() == 3 ? nonnegative(args[1]) : 0;
            const auto n = args.size() == 3 ? nonnegative(args[2]) : size;
            check_range(size,a,n);
            if (source.packed) {
                auto range = std::span(*source.packed).subspan(a,n);
                if (name == "Sort") std::sort(range.begin(),range.end());
                else std::reverse(range.begin(),range.end());
            } else if (name == "Sort") sort_numbers(std::span(values).subspan(a,n),source.content.kind);
            else for (Va i = 0; i < n/2; ++i) {
                auto& left = values[a+i];
                auto& right = values[a+n-1-i];
                const auto temp = copy(left);
                assign(left,copy(right));
                assign(right,temp);
            }
            return {};
        }
        if (name == "IndexOf" && args.size() >= 2 && args.size() <= 4) {
            const auto a = args.size() >= 3 ? nonnegative(args[2]) : 0;
            if (a > size) fault("System.ArgumentOutOfRangeException","invalid search offset");
            const auto n = args.size() == 4 ? nonnegative(args[3]) : size-a;
            if (n > size-a) fault("System.ArgumentOutOfRangeException","invalid search length");
            for (Va i = a; i < a+n; ++i)
                if (equal_values(source.get(i),args[1])) return Value::i4(i);
            return Value::i4(UINT32_MAX);
        }
        fail("unsupported managed Array member " + name);
    }
