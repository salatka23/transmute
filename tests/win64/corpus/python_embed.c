// Freestanding client of the public CPython 3.5 embedding and marshal APIs.
typedef unsigned short W;
typedef struct File File;
#define DLL __declspec(dllimport)
DLL const char *Py_GetVersion(void);
DLL const char *Py_GetPlatform(void);
DLL int Py_IsInitialized(void);
DLL void Py_InitializeEx(int);
DLL void Py_SetPath(const W*);
DLL void Py_SetProgramName(W*);
DLL int PyRun_SimpleString(const char*);
DLL void Py_Finalize(void);
DLL void *PyErr_Occurred(void);
DLL void PyMarshal_WriteLongToFile(long,File*,int);
DLL long PyMarshal_ReadLongFromFile(File*);
DLL extern int Py_NoSiteFlag, Py_NoUserSiteDirectory, Py_IsolatedFlag;
DLL extern int Py_IgnoreEnvironmentFlag, Py_DontWriteBytecodeFlag;
DLL int puts(const char*);
DLL File *_wfopen(const W*,const W*);
DLL int fclose(File*);
DLL int fseek(File*,long,int);

#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)
static int prefix(const char *text, const char *expected) {
    if (!text) return 0;
    for (; *expected; ++text,++expected) if (*expected!=*text) return 0;
    return 1;
}

int entry(unsigned mode) {
    CHECK(prefix(Py_GetVersion(),"3.5.3 ") && prefix(Py_GetPlatform(),"win32") && !Py_IsInitialized());
    CHECK(puts("CPython 3.5.3 win32")>=0);
    if (!mode) return 0;

    static W program[]=L"C:\\embed.exe";
    Py_NoSiteFlag=1;
    Py_NoUserSiteDirectory=1;
    Py_IsolatedFlag=1;
    Py_IgnoreEnvironmentFlag=1;
    Py_DontWriteBytecodeFlag=1;
    Py_SetProgramName(program);
    Py_SetPath(L"C:\\Lib");
    Py_InitializeEx(0);
    CHECK(Py_IsInitialized());

    // A real FILE* crosses from the executable to python35.dll and back.
    File *file=_wfopen(L"C:\\Temp\\marshal-Δ.bin",L"w+b");
    CHECK(file);
    PyMarshal_WriteLongToFile(0x5132857f,file,4);
    CHECK(!PyErr_Occurred() && !fseek(file,0,0));
    CHECK(PyMarshal_ReadLongFromFile(file)==0x5132857f && !PyErr_Occurred() && !fclose(file));

    int failed=PyRun_SimpleString(
        "import sys, os\n"
        "assert sys.platform == 'win32' and sys.maxsize == (1 << 63)-1\n"
        "assert sys.flags.isolated and sys.flags.no_site\n"
        "assert sys.path == ['C:\\\\Lib']\n"
        "with open('C:/Temp/result-\\u03A9.txt', 'w', encoding='utf-8') as f:\n"
        "    print('Python', sum(i*i for i in range(129)), file=f)\n"
        "import winreg as reg\n"
        "with reg.CreateKeyEx(reg.HKEY_CURRENT_USER, r'Software\\Embedded', 0, reg.KEY_ALL_ACCESS) as base:\n"
        "    reg.SetValue(base, 'Child', reg.REG_SZ, 'old-form-Ω')\n"
        "    reg.SetValueEx(base, 'Label-雪', 0, reg.REG_SZ, 'guest')\n"
        "    reg.SetValueEx(base, 'Number', 0, reg.REG_DWORD, 700700)\n"
        "    assert reg.QueryInfoKey(base)[:2] == (1, 2)\n"
        "    child = reg.EnumKey(base, 0)\n"
        "    assert child == 'Child'\n"
        "    values = sorted(reg.EnumValue(base, i) for i in range(2))\n"
        "    assert values == [('Label-雪', 'guest', reg.REG_SZ), ('Number', 700700, reg.REG_DWORD)]\n"
        "    with open('C:/Temp/registry.bin', 'wb') as f:\n"
        "        f.write(reg.QueryValue(base, child.upper()).encode('utf-8'))\n"
        "        f.write(values[1][1].to_bytes(4, 'little'))\n"
        "    reg.DeleteKey(base, 'child')\n"
        "    reg.DeleteValue(base, 'NUMBER')\n"
        "    assert reg.QueryInfoKey(base)[:2] == (0, 1)\n"
        "import time\n"
        "tick = time.gmtime(951827696)\n"
        "assert (tick.tm_yday, tick.tm_wday) == (60, 1)\n"
        "assert time.mktime(tick) == 951827696\n"
        "with open('C:/Temp/calendar.txt', 'w', encoding='ascii') as f:\n"
        "    print(time.strftime('%Y-%m-%d %A %H:%M:%S', tick), file=f)\n"
        "print('embedded Python OK')\n");
    Py_Finalize();
    CHECK(!failed && !Py_IsInitialized());
    return 0;
}
