// Cooperative continuations. A pending await owns a copy of the compiler's
// state machine in managed storage, never a byref to a returned stack frame.
// Task.Yield posts to the ready queue; completing a TaskCompletionSource
// resumes its registered waiters. Synchronous awaits do neither.
    static constexpr std::string_view task_name = "System.Threading.Tasks.Task";
    static constexpr std::string_view result_task = "System.Threading.Tasks.Task`1";
    static constexpr std::string_view completion_source = "System.Threading.Tasks.TaskCompletionSource`1";
    static constexpr std::string_view yieldable = "System.Runtime.CompilerServices.YieldAwaitable";
    static constexpr std::string_view yield_awaiter = "System.Runtime.CompilerServices.YieldAwaitable+YieldAwaiter";
    static bool task_builder(std::string_view name) {
        return name == "System.Runtime.CompilerServices.AsyncTaskMethodBuilder" ||
               name == "System.Runtime.CompilerServices.AsyncTaskMethodBuilder`1";
    }
    static bool configured_task(std::string_view name) {
        return name == "System.Runtime.CompilerServices.ConfiguredTaskAwaitable" ||
               name == "System.Runtime.CompilerServices.ConfiguredTaskAwaitable`1";
    }
    static bool task_awaiter(std::string_view name) {
        return name == "System.Runtime.CompilerServices.TaskAwaiter" ||
               name == "System.Runtime.CompilerServices.TaskAwaiter`1" ||
               name == "System.Runtime.CompilerServices.ConfiguredTaskAwaitable+ConfiguredTaskAwaiter" ||
               name == "System.Runtime.CompilerServices.ConfiguredTaskAwaitable`1+ConfiguredTaskAwaiter";
    }
    static bool async_record(std::string_view name) {
        return task_builder(name) || task_awaiter(name) || configured_task(name) ||
               name == yieldable || name == yield_awaiter;
    }
    static bool async_type(const Metadata& image, Token token) {
        return (token>>24) == 1 && async_record(image.type_name(token));
    }
    static bool task_type(std::string_view name) {
        return name == task_name || name == result_task || name == completion_source || async_record(name);
    }

    enum TaskState : Token { Pending, Completed, Faulted, Canceled };
    Value new_task(Type result) {
        const auto ref = allocate(Item::Task,Pending);
        auto& task = object(ref);
        task.content = assemblies_.definition(result);
        heap_.grow(ref,sizeof(Value));
        task.elements.push_back(initial(result)); // result followed by saved waiters
        return ref;
    }
    Value task_record(Type type, Value task) {
        auto record = initial(type);
        const auto ref = storage(record);
        heap_.grow(ref,64);
        object(ref).fields.emplace(0,task);
        return record;
    }
    Value underlying_task(Value receiver) {
        auto& fields = object(storage(dereference(receiver))).fields;
        if (!fields.contains(0)) fault("System.NullReferenceException","uninitialized task awaiter");
        const auto task = fields.at(0);
        object(task,Item::Task);
        return task;
    }
    const Method& move_next(Type type) {
        type = assemblies_.definition(type);
        if (!type.image || (type.token>>24) != 2 || (type.kind != ValueType && type.kind != Class))
            fail("unsupported managed state machine type");
        const auto& image = *type.image;
        auto& method = state_methods_[type];
        if (method) return *method;
        bool state_machine{};
        for (Word rid = 1; rid <= image.count(1); ++rid) {
            const Token token = 0x01000000|rid;
            if (image.type_name(token) == "System.Runtime.CompilerServices.IAsyncStateMachine" &&
                image.assignable(type.token,token)) {
                state_machine = true;
                break;
            }
        }
        if (!state_machine) fail("missing IAsyncStateMachine implementation");
        const auto [start,end] = image.members(type.token,false);
        for (Word rid = start; rid < end; ++rid) {
            const auto name = image.string(image.cell(6,rid,3));
            if (name != "MoveNext" && name != "System.Runtime.CompilerServices.IAsyncStateMachine.MoveNext")
                continue;
            const auto& candidate = image.method(0x06000000|rid);
            if (candidate.signature == Signature{true,0,{Void},{}}) {
                if (method) fail("ambiguous MoveNext implementation");
                method = &candidate;
            }
        }
        if (!method) fail("missing MoveNext implementation");
        return *method;
    }
    Value state_receiver(Value address, Type type) {
        const auto value = dereference(address);
        if (type.kind == ValueType) {
            if (value.kind != Kind::Record || value.shape != initial(type).shape)
                fail("incompatible value type state machine");
            return address;
        }
        if (type.kind != Class || !value.bits || !matches(value,type)) fail("incompatible state machine");
        return value;
    }
    void resume_machine(Value saved, unsigned depth) {
        const auto type = object(saved,Item::Box).content;
        const auto& step = move_next(type);
        const auto self = state_receiver(Value::address(Kind::Box,saved.bits,0),type);
        ++result_.resumptions;
        call(step,{self},depth+1);
    }
    // Snapshot the complete enumerable before attaching a single waiter.
    // Its elements can repeat or finish while an iterator runs guest code.
    // A group holds one pending registration per occurrence, and delivers
    // values and faults in input order after the last completion.
    Value when_all(Value source, const Context& context, unsigned depth) {
        if (context.method.size() > 1) fail("invalid WhenAll signature");
        const auto element_type = context.method.empty() ? Type{Void} : assemblies_.definition(context.method[0]);
        const auto it = cursor(source);
        const auto holder = allocate(Item::TaskGroup);
        Heap::Roots root(heap_,[&] { heap_.trace(holder); heap_.trace(it); });
        auto& group = object(holder);
        group.content = element_type;
        while (advance(it,depth+1)) {
            const auto part = object(it).elements.front();
            if (part == Value::ref()) fault("System.ArgumentException","null task in group");
            const auto& task = object(part,Item::Task);
            if (element_type.kind != Void && !assemblies_.same(task.content,element_type))
                fail("incompatible group element");
            heap_.grow(holder,sizeof(Value));
            group.elements.push_back(part);
        }
        const auto output = new_task(element_type.kind == Void ? element_type :
                                     Type{Vector,element_type.kind,element_type.token,element_type.image});
        group.inner = output;
        object(output).inner = holder;
        for (auto part : group.elements) {
            auto& task = object(part);
            if (task.type == Pending) {
                heap_.grow(part,sizeof(Value));
                task.elements.push_back(holder);
                ++group.version;
            }
        }
        if (!group.version) finish_group(holder,depth);
        return output;
    }
    void finish_group(Value holder, unsigned depth) {
        if (depth >= 256) fail("managed task dependency depth limit");
        const auto& group = object(holder,Item::TaskGroup);
        const auto output = group.inner;
        auto canceled = Value::ref(), errors = Value::ref();
        for (auto part : group.elements) {
            const auto& task = object(part,Item::Task);
            if (task.type == Pending) fail("incomplete task group");
            if (task.type == Canceled && !canceled.bits) canceled = task.inner;
            if (task.type != Faulted) continue;
            if (!errors.bits) errors = allocate(Item::ErrorList);
            auto& list = object(errors).elements;
            if (task.fields.contains(0)) {
                const auto& nested = object(task.fields.at(0),Item::ErrorList).elements;
                heap_.grow(errors,nested.size()*sizeof(Value));
                list.insert(list.end(),nested.begin(),nested.end());
            } else {
                heap_.grow(errors,sizeof(Value));
                list.push_back(task.inner);
            }
        }
        if (errors.bits) {
            heap_.grow(output,64);
            object(output).fields.emplace(0,errors);
            finish_task(output,object(errors).elements.at(0),Faulted,depth+1);
        } else if (canceled.bits) finish_task(output,canceled,Canceled,depth+1);
        else {
            Value result;
            if (group.content.kind != Void) {
                result = sequence(group.elements.size(),group.content);
                auto& values = object(result);
                for (std::size_t i = 0; i < values.length(); ++i)
                    array_assign(values,i,copy(object(group.elements[i]).elements.at(0)));
            }
            finish_task(output,result,Completed,depth+1);
        }
    }
    bool finish_task(Value ref, Value result, TaskState outcome, unsigned depth) {
        auto& task = object(ref,Item::Task);
        if (outcome != Completed && result == Value::ref()) fault("System.ArgumentNullException","null task exception");
        if (task.type != Pending) return false;
        if (outcome != Completed) {
            if (!object(result).exception) fail("invalid task exception");
            task.inner = result;
        } else {
            if (task.content.kind != Void) task.elements[0] = checked_element(task.content,result);
            task.inner = Value::ref();
        }
        task.type = outcome;
        // Keep the remaining suspended frames traced across each resumed
        // MoveNext, which may allocate or explicitly request a collection.
        for (std::size_t i = 1; i < task.elements.size(); ++i) {
            const auto saved = task.elements[i];
            auto& waiter = object(saved);
            if (waiter.tag == Item::TaskGroup) {
                if (!waiter.version) fail("repeated task group completion");
                if (!--waiter.version) finish_group(saved,depth);
            } else resume_machine(saved,depth);
        }
        task.elements.resize(1);
        return true;
    }
    Value task_exception(const Item& task) {
        auto wrapped = exception("System.AggregateException","one or more task errors");
        object(wrapped).inner = task.inner;
        auto list = task.fields.contains(0) ? task.fields.at(0) : Value::ref();
        if (!list.bits) {
            list = allocate(Item::ErrorList);
            heap_.grow(list,sizeof(Value));
            object(list).elements.push_back(task.inner);
        }
        heap_.grow(wrapped,64);
        object(wrapped).fields.emplace(0,list);
        return wrapped;
    }
    Value task_result(Value ref, bool aggregate, unsigned depth) {
        auto& task = object(ref,Item::Task);
        while (task.type == Pending) {
            if (ready_.empty()) fail("managed task blocked without a runnable continuation");
            const auto saved = ready_.front();
            Heap::Roots root(heap_,[&] { heap_.trace(saved); });
            ready_.pop_front();
            resume_machine(saved,depth);
        }
        if (task.type == Faulted || task.type == Canceled)
            throw Signal{aggregate ? task_exception(task) : task.inner,{},{},!aggregate};
        return copy(task.elements.at(0));
    }
    void suspend_machine(Value output, Value awaiter, Value address, const Context& context) {
        if (context.method.size() != 2 || !awaiter.address()) fail("invalid async continuation signature");
        const auto awaiter_type = context.method[0];
        const auto type = context.method[1];
        if (!awaiter_type.image || !async_type(*awaiter_type.image,awaiter_type.token))
            fail("unsupported managed awaiter");
        const auto name = awaiter_type.image->type_name(awaiter_type.token);
        if (name != yield_awaiter && !task_awaiter(name)) fail("unsupported managed awaiter");
        if (dereference(awaiter).shape != initial(awaiter_type).shape) fail("mismatched managed awaiter");
        state_receiver(address,type);
        move_next(type);
        const auto holder = allocate(Item::Box);
        heap_.grow(holder,sizeof(Value));
        auto& saved = object(holder);
        saved.content = type;
        saved.elements.push_back(copy(dereference(address)));
        auto& task = object(output,Item::Task);
        if (task.type != Pending) fail("cannot suspend a completed task");
        task.inner = holder;
        if (name == yield_awaiter) ready_.push_back(holder);
        else {
            const auto dependency = underlying_task(awaiter);
            auto& awaited = object(dependency,Item::Task);
            if (awaited.type != Pending) ready_.push_back(holder);
            else {
                heap_.grow(dependency,sizeof(Value));
                awaited.elements.push_back(holder);
            }
        }
        ++result_.suspensions;
    }
    Value async_api(const Method& m, std::span<const Value> args, const Context& context, unsigned depth) {
        const auto& type = m.type;
        const auto& name = m.name;
        if (!m.signature.instance) {
            if (type == task_name && name == "Yield" && args.empty()) return initial(m.signature.result);
            if (type == task_name && (name == "FromResult" || name == "FromException") && args.size() == 1) {
                if (context.method.size() > 1 || (name == "FromResult" && context.method.empty()))
                    fail("invalid Task factory signature");
                const auto ref = new_task(context.method.empty() ? Type{Void} : context.method.front());
                finish_task(ref,args.front(),name == "FromException" ? Faulted : Completed,depth);
                return ref;
            }
            if (type == task_name && name == "WhenAll" && args.size() == 1)
                return when_all(args.front(),context,depth);
            const bool delay = type == task_name && name == "Delay" && args.size() == 1 &&
                               m.signature.args[0].kind == I4;
            if (delay && args.front().integer() < -1)
                fault("System.ArgumentOutOfRangeException","invalid task delay");
            if ((type == task_name && name == "get_CompletedTask" && args.empty()) ||
                (delay && args.front().integer() == 0)) {
                const auto ref = new_task({Void});
                finish_task(ref,{},Completed,depth);
                return ref;
            }
            if (task_builder(type) && name == "Create" && args.empty()) {
                const auto result = context.owner.empty() ? Type{Void} : context.owner.front();
                return task_record(m.signature.result,new_task(result));
            }
            fail("unsupported task factory " + type + "::" + name);
        }
        if (args.empty()) fail("missing asynchronous receiver");
        const auto self = args[0];
        if (type == task_name || type == result_task) {
            const auto& task = object(self,Item::Task);
            // This scheduler has no installed SynchronizationContext. Both
            // capture choices therefore observe the same ready queue.
            if (name == "ConfigureAwait" && args.size() == 2 && m.signature.args[0].kind == Boolean)
                return task_record(m.signature.result,self);
            if (args.size() == 1) {
                if (name == "get_IsCompleted") return Value::i4(task.type != Pending);
                if (name == "get_IsFaulted") return Value::i4(task.type == Faulted);
                if (name == "get_IsCompletedSuccessfully") return Value::i4(task.type == Completed);
                if (name == "get_IsCanceled") return Value::i4(task.type == Canceled);
                if (name == "get_Exception") return task.type == Faulted ? task_exception(task) : Value::ref();
                if (name == "get_Result" || name == "Wait") return task_result(self,true,depth);
                if (name == "GetAwaiter") return task_record(m.signature.result,self);
            }
        }
        if (configured_task(type) && name == "GetAwaiter" && args.size() == 1)
            return task_record(m.signature.result,underlying_task(self));
        if (type == yieldable && name == "GetAwaiter" && args.size() == 1)
            return initial(m.signature.result);
        if (type == yield_awaiter && args.size() == 1) {
            if (name == "get_IsCompleted") return Value::i4(0);
            if (name == "GetResult") return {};
        }
        if (task_awaiter(type) && args.size() == 1) {
            const auto ref = underlying_task(self);
            if (name == "get_IsCompleted") return Value::i4(object(ref).type != Pending);
            if (name == "GetResult") return task_result(ref,false,depth);
        }
        if (type == completion_source || task_builder(type)) {
            if (type == completion_source && name == ".ctor" && args.size() == 1 && context.owner.size() == 1) {
                auto& source = object(self,Item::CompletionSource);
                if (source.inner.bits) fail("repeated TaskCompletionSource constructor");
                source.inner = new_task(context.owner.front());
                return {};
            }
            const auto ref = type == completion_source ? object(self,Item::CompletionSource).inner : underlying_task(self);
            if (name == "get_Task" && args.size() == 1) return ref;
            if (name == "Start" && args.size() == 2 && context.method.size() == 1 && task_builder(type)) {
                const auto state = context.method.front();
                const auto& step = move_next(state);
                return call(step,{state_receiver(args[1],state)},depth+1);
            }
            if ((name == "AwaitOnCompleted" || name == "AwaitUnsafeOnCompleted") && args.size() == 3 &&
                task_builder(type)) {
                suspend_machine(ref,args[1],args[2],context);
                return {};
            }
            if (type == completion_source && (name == "SetCanceled" || name == "TrySetCanceled") &&
                args.size() == 1) {
                const auto error = exception("System.Threading.Tasks.TaskCanceledException","task canceled");
                const auto changed = finish_task(ref,error,Canceled,depth);
                if (name == "TrySetCanceled") return Value::i4(changed);
                if (!changed) fault("System.InvalidOperationException","task has already completed");
                return {};
            }
            const auto failed = name == "SetException" || name == "TrySetException";
            if ((failed || name == "SetResult" || name == "TrySetResult") &&
                (args.size() == 2 || (args.size() == 1 && !failed && object(ref).content.kind == Void))) {
                auto outcome = failed ? Faulted : Completed;
                if (failed && args[1].bits && task_builder(type)) {
                    const auto& cause = object(args[1]);
                    if (!cause.exception) fail("invalid task exception");
                    const auto& error = cause.exception->base;
                    if (error == "System.OperationCanceledException" ||
                        error == "System.Threading.Tasks.TaskCanceledException") outcome = Canceled;
                }
                const auto changed = finish_task(ref,args.size() == 2 ? args[1] : Value{},outcome,depth);
                if (name.starts_with("Try")) return Value::i4(changed);
                if (!changed) fault("System.InvalidOperationException","task has already completed");
                return {};
            }
        }
        fail("unsupported asynchronous operation " + type + "::" + name);
    }
