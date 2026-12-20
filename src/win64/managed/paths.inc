// Lexical operations use Windows separators regardless of the host. Paths
// requiring a drive or current directory are resolved by the guest runtime.
    static std::optional<char16_t> path_field(std::string_view name) {
        if (name == "DirectorySeparatorChar") return u'\\';
        if (name == "AltDirectorySeparatorChar") return u'/';
        if (name == "VolumeSeparatorChar") return u':';
        if (name == "PathSeparator") return u';';
        return std::nullopt;
    }
    static bool separator(char16_t c) { return c == u'\\' || c == u'/'; }
    static bool drive(View path) {
        if (path.size() < 2 || path[1] != u':') return false;
        const auto c = path[0];
        return (c >= u'A' && c <= u'Z') || (c >= u'a' && c <= u'z');
    }
    static std::size_t root_length(View path) {
        if (drive(path)) return 2+(path.size() > 2 && separator(path[2]));
        if (path.empty() || !separator(path[0])) return 0;
        if (path.size() < 2 || !separator(path[1])) return 1;
        std::size_t index = 2;
        if (path.size() >= 4 && (path[2] == u'?' || path[2] == u'.') && separator(path[3])) {
            if (drive(path.substr(4))) return 4+root_length(path.substr(4));
            if (path.size() >= 8 && path.substr(4,3) == u"UNC" && separator(path[7])) index = 8;
            else return 4;
        }
        // A UNC root includes the server and share, excluding any
        // directory separator that follows the share name.
        while (index < path.size() && !separator(path[index])) ++index;
        if (index < path.size()) ++index;
        while (index < path.size() && !separator(path[index])) ++index;
        return index;
    }
    static Text windows_path(View path) {
        Text value(path);
        std::replace(value.begin(),value.end(),u'/',u'\\');
        return value;
    }
    Value full_path(View path) {
        if (!host_.path) fail("guest path service unavailable");
        progress();
        auto reply = host_.path(path);
        if (reply.error) file_error(reply.error);
        if (!path.empty() && separator(path.back()) && !reply.path.empty() && !separator(reply.path.back()))
            reply.path += u'\\';
        return text(std::move(reply.path));
    }
    Value combine_paths(std::span<const Value> args, bool join) {
        if (args.size() == 1) {
            const auto& parts = require_array(args.front());
            if (parts.content.kind != String) fail("expected path components");
            args = parts.elements;
        }
        Text result;
        for (auto part : args) {
            const auto path = string_view(part,join);
            if (path.empty()) continue;
            if (!join && root_length(path)) result.clear();
            if (!result.empty() && !separator(result.back()) &&
                (join ? !separator(path[0]) : result.back() != u':')) append_text(result,u"\\");
            append_text(result,path);
        }
        return text(std::move(result));
    }
    Value path_api(const Method& m, std::span<const Value> args) {
        const auto& name = m.name;
        if (m.signature.instance) fail("invalid path receiver");
        if (m.type == "System.IO.Directory" && name == "GetCurrentDirectory" && args.empty()) return full_path({});
        if (m.type != "System.IO.Path" || args.empty()) fail("unsupported managed directory member " + name);
        if (name == "Combine" || name == "Join") return combine_paths(args,name == "Join");
        if (name == "GetFullPath" && args.size() == 1) {
            const auto path = string_view(args[0]);
            if (path.empty() || trim(path).empty() || path.find(char16_t{}) != View::npos)
                fault("System.ArgumentException","invalid full path");
            return full_path(path);
        }
        const auto path = string_view(args[0],true);
        const auto root = root_length(path);
        const auto delim = path.find_last_of(u"\\/");
        const auto start = std::max(root,delim == View::npos ? std::size_t{} : delim+1);
        const auto leaf = path.substr(start);
        const auto dot = leaf.rfind(u'.');
        const bool extension = dot != View::npos && dot+1 < leaf.size();
        if (args.size() == 1) {
            if (name == "IsPathRooted") return Value::i4(root != 0);
            if (name == "IsPathFullyQualified")
                return Value::i4((drive(path) && root == 3) || (!drive(path) && root >= 2));
            if (name == "HasExtension") return Value::i4(extension);
            if (name == "GetPathRoot")
                return trim(path).empty() ? Value::ref() : text(windows_path(path.substr(0,root)));
            if (name == "GetDirectoryName") {
                if (path.size() <= root || trim(path).empty()) return Value::ref();
                auto end = start;
                while (end > root && separator(path[end-1])) --end;
                return text(windows_path(path.substr(0,end)));
            }
            if (name == "GetFileName") return args[0].bits ? text(Text(leaf)) : Value::ref();
            if (name == "GetFileNameWithoutExtension")
                return args[0].bits ? text(Text(leaf.substr(0,dot))) : Value::ref();
            if (name == "GetExtension")
                return args[0].bits ? text(extension ? Text(leaf.substr(dot)) : Text{}) : Value::ref();
        }
        if (name == "ChangeExtension" && args.size() == 2) {
            if (path.empty()) return args[0];
            Text output(path.substr(0,dot == View::npos ? path.size() : start+dot));
            if (args[1] != Value::ref()) {
                const auto suffix = string_view(args[1]);
                if (!suffix.starts_with(u'.')) append_text(output,u".");
                append_text(output,suffix);
            }
            return text(std::move(output));
        }
        fail("unsupported System.IO.Path member " + name);
    }
