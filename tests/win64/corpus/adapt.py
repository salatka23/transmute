"""Small, checked substitutions for the two FX cases that normally need the STL."""


def replace(text, old, new):
    if text.count(old) != 1:
        raise ValueError(f"FX corpus source changed at {old!r}")
    return text.replace(old, new)


def tls(text):
    """Retain the C++ thread_local objects, compiler constructors and destructors."""
    for name in ("string_inits", "trackers_constructed", "trackers_destroyed", "fls_callbacks"):
        text = replace(text, f"std::atomic<int> {name}", f"volatile LONG {name}")
        text = replace(text, f"{name}++", f"InterlockedIncrement(&{name})")
        text = text.replace(f"{name}.load()", f"static_cast<int>({name})")
    text = replace(text, "static std::string make_string()", """struct Text { char bytes[32]; };
static Text make_string()""")
    text = replace(text, 'return std::string("dynamic-") + std::to_string(41 + 1);',
                   'Text text{}; snprintf(text.bytes, sizeof text.bytes, "dynamic-%d", 41 + 1); return text;')
    text = replace(text, 'tls_string += "-" + std::to_string(id);',
                   """size_t used = strlen(tls_string.bytes);
    snprintf(tls_string.bytes + used, sizeof tls_string.bytes - used, "-%d", id);""")
    text = text.replace("std::string", "Text").replace(".c_str()", ".bytes")
    text = replace(text, "std::vector<Result> results(6);", "Result results[6]{};")
    text = replace(text, "std::vector<std::thread> threads;", "HANDLE threads[6];")
    text = replace(text, "threads.emplace_back(worker, i + 1, &results[i]);",
                   "threads[i] = start_worker([&, i] { worker(i + 1, &results[i]); });")
    return replace(text, "for (auto& t : threads) t.join();", "join_workers(threads);")


def threads(text):
    """Keep the original Win32 tests and substitute equivalent SDK-free workers."""
    first = text.index("static void test_std_sync()")
    last = text.index("struct PingPong", first)
    text = text[:first] + '#include "sync_win32.hpp"\n\n' + text[last:]
    text = replace(text, "std::atomic<long long> inconsistent{0};", "long long inconsistent{0};")
    text = replace(text, "s->inconsistent++;", "__atomic_add_fetch(&s->inconsistent, 1, __ATOMIC_SEQ_CST);")
    text = replace(text, "s.inconsistent.load()", "__atomic_load_n(&s.inconsistent, __ATOMIC_SEQ_CST)")
    text = replace(text, """std::vector<std::thread> threads;
    for (int i = 0; i < 2; i++) threads.emplace_back(srw_writer, &s);
    for (int i = 0; i < 2; i++) threads.emplace_back(srw_reader, &s);
    for (auto& t : threads) t.join();""", """HANDLE threads[4];
    for (int i = 0; i < 2; i++) threads[i] = start_worker([&] { srw_writer(&s); });
    for (int i = 0; i < 2; i++) threads[i+2] = start_worker([&] { srw_reader(&s); });
    join_workers(threads);""")
    text = replace(text, "std::atomic<int> sleepers{0};", "volatile LONG sleepers{0};")
    text = replace(text, "std::vector<std::thread> threads;", "HANDLE threads[8];")
    text = replace(text, "threads.emplace_back([&, i]", "threads[i] = start_worker([&, i]")
    text = replace(text, "std::this_thread::sleep_for(std::chrono::milliseconds(1 + i));", "Sleep(1 + i);")
    text = replace(text, "std::this_thread::yield();", "Sleep(0);")
    text = replace(text, "sleepers++;", "InterlockedIncrement(&sleepers);")
    text = replace(text, "for (auto& th : threads) th.join();", "join_workers(threads);")
    return replace(text, "sleepers.load()", "static_cast<int>(sleepers)")
