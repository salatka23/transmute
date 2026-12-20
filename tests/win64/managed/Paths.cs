using System;
using System.IO;

class Paths
{
    static string Portable(string input) { return input.Replace(Path.DirectorySeparatorChar, '/'); }
    static int Main(string[] args)
    {
        string leaf = args[0];
        string path = Path.Combine("root", "branch", leaf);
        if (Portable(path) != "root/branch/" + leaf) return 70;
        if (Path.GetFileName(path) != leaf || Portable(Path.GetDirectoryName(path)) != "root/branch")
            return 71;
        if (Path.IsPathRooted(path) || !Path.IsPathRooted("/root")) return 72;
        if (Path.Combine("discard", "/root") != "/root") return 73;
        if (Path.ChangeExtension("node.bin", null) != "node" || Path.ChangeExtension("node", "") != "node.")
            return 74;
        if (Path.HasExtension("name.") || Path.HasExtension("folder.txt/name") || !Path.HasExtension("name.dat"))
            return 75;
        if (Path.GetExtension(null) != null || Path.GetFileName(null) != null) return 76;
        if (Path.GetFileName("folder/") != "" || Path.GetExtension("folder.txt/name") != "") return 77;
        try { Path.Combine("root", null); return 78; } catch (ArgumentNullException) { }
        try { Path.GetFullPath(""); return 79; } catch (ArgumentException) { }

        string full = Path.GetFullPath(Path.Combine("sub", "..", leaf));
        if (Path.GetFileName(full) != leaf || !Path.IsPathRooted(full)) return 80;
        if (full != Path.Combine(Directory.GetCurrentDirectory(), leaf)) return 81;
        if (Path.DirectorySeparatorChar == '\\')
        {
            if (Path.AltDirectorySeparatorChar != '/' || Path.VolumeSeparatorChar != ':' || Path.PathSeparator != ';')
                return 82;
            if (Path.GetPathRoot(@"C:\foo\bar") != @"C:\" || !Path.IsPathRooted(@"C:relative")) return 83;
            if (Path.GetPathRoot(@"\\server\share\folder") != @"\\server\share") return 84;
            if (Path.GetFileName(@"one\two/three\hello.bin") != "hello.bin") return 85;
            if (Path.Combine(@"C:", "relative") != "C:relative") return 86;
            if (Path.GetFullPath(@"C:\one\..\foo") != @"C:\foo") return 87;
        }
        var changed = Path.ChangeExtension(path, "bak");
        string stem = Path.GetFileNameWithoutExtension(path);
        string extension = Path.GetExtension(path);
        Console.WriteLine("{0}|{1}|{2}", stem, extension, Portable(changed));
        return (stem.Length + extension.Length) & 63;
    }
}
