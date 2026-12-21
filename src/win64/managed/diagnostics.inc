// Guest diagnostics contain only CLI symbols and the failing IL offsets.
// Method descriptors belong to the invocation's loaded images, which outlive
// every trace. No native return address, symbol or host file path is used.
    void install_exception(Value ref, std::string_view type) {
        auto& error = object(ref);
        if (error.exception) fail("repeated exception constructor");
        heap_.grow(ref,sizeof(ExceptionData)+type.size());
        error.exception = std::make_unique<ExceptionData>();
        error.exception->base = type;
    }
    std::string exception_name(const Item& error) const {
        if (!error.exception) fail("expected a managed exception");
        if (error.tag != Item::Instance) return error.exception->base;
        const auto& type = classes_.at(error.type-1);
        return type.image->type_name(type.definition);
    }
    void capture_frame(Value error, Word id, const Frame& frame, bool reset) {
        auto& cause = object(error);
        if (!cause.exception) fail("tracing a non-exception");
        auto& trace = cause.exception->trace;
        // An explicit throw starts a new trace. A CIL rethrow continues
        // through the handling frame, retaining its original IL position.
        if (reset) trace.clear();
        if (!trace.empty() && trace.back().id == id) return;
        const auto used = trace.size();
        if (used == trace.capacity()) {
            const auto capacity = used ? 2*used : 4;
            if (capacity > 4096) fail("managed exception trace limit");
            heap_.grow(error,(capacity-used)*sizeof(TracePoint));
            trace.reserve(capacity);
        }
        trace.push_back({frame.method,id,static_cast<Word>(frame.ip)});
    }
    static std::string trace_type(Type type) {
        if (!type.kind) return "?"; // Nested array element unavailable in an erased signature.
        if (type.kind == Var || type.kind == MethodVar)
            return (type.kind == Var ? "!" : "!!")+std::to_string(type.token);
        if (type.kind == Vector) return trace_type(element_type(type))+"[]";
        if (type.kind == ByRef) return trace_type(element_type(type))+"&";
        if (type.kind == Pointer) return trace_type(element_type(type))+"*";
        return reflected_name(type);
    }
    static void append_trace(Text& output, const Item& error) {
        if (!error.exception) fail("invalid managed exception");
        for (const auto& frame : error.exception->trace) {
            if (!output.empty()) append_text(output,u"\r\n");
            append_text(output,u"   at ");
            append_text(output,widen(frame.method->type));
            append_text(output,u".");
            append_text(output,widen(frame.method->name));
            append_text(output,u"(");
            const auto& args = frame.method->signature.args;
            for (std::size_t i = 0; i < args.size(); ++i) {
                if (i) append_text(output,u", ");
                append_text(output,widen(trace_type(args[i])));
            }
            append_text(output,u") [IL_");
            append_text(output,widen(hex(frame.offset,4)));
            append_text(output,u"]");
        }
    }
    Text diagnostic(Value error) {
        Text output;
        std::vector<const Item*> chain;
        for (auto current = error; current.bits; ) {
            if (chain.size() == 256) fail("managed inner exception limit");
            const auto& item = object(current);
            if (!chain.empty()) append_text(output,u" ---> ");
            append_text(output,widen(exception_name(item)));
            if (!item.text.empty()) {
                append_text(output,u": ");
                append_text(output,item.text);
            }
            chain.push_back(&item);
            current = item.inner;
        }
        while (!chain.empty()) {
            append_trace(output,*chain.back());
            chain.pop_back();
            if (!chain.empty()) append_text(output,u"\r\n   --- End of inner exception stack trace ---");
        }
        return output;
    }
    Value base_exception(Value current) {
        for (unsigned depth = 0; depth < 256; ++depth) {
            const auto& item = object(current);
            if (!item.exception) fail("invalid inner exception");
            if (!item.inner.bits) return current;
            if (item.exception->base == "System.AggregateException" && item.fields.contains(0) &&
                object(item.fields.at(0),Item::ErrorList).elements.size() != 1) return current;
            current = item.inner;
        }
        fail("managed inner exception limit");
    }
