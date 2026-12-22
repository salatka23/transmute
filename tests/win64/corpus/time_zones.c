// Local time as programs see it: the zone's rules, conversions, the C runtime
// and the registry. time_zones.py compares every line with Python's zone data.
#include "compat.h"

typedef long long I;
typedef unsigned short WORD;
typedef struct { WORD year, month, weekday, day, hour, minute, second, ms; } Clock;
typedef struct { LONG bias; WCHAR standard[32]; Clock to_standard; LONG standard_bias; WCHAR daylight[32];
                 Clock to_daylight; LONG daylight_bias; WCHAR key[128]; BYTE disabled; } Zone;
typedef struct { int sec, min, hour, day, month, year, wday, yday, dst; } Tm;
typedef struct { DWORD cb, pad; char *reserved, *desktop, *title; DWORD values[8]; WCHAR show, size; DWORD pad2;
                 BYTE* data; HANDLE in, out, err; } Startup;
typedef struct { HANDLE process, thread; DWORD pid, tid; } Process;
_Static_assert(sizeof(Zone) == 432 && sizeof(Startup) == 104,"layouts");
#define CHECK(c) do { if (!(c)) { printf("line %d: error %lu\n",__LINE__,GetLastError()); return 1; } } while (0)
#define GET(module,type,name) __typeof__(type) name = (__typeof__(type))GetProcAddress(module,#name); if (!name) { printf("no %s\n",#name); return 2; }

static const char* plain(const WCHAR* wide) { // one text at a time
    static char text[128];
    int i = 0;
    for (; wide[i] && i < 127; ++i) text[i] = (char)wide[i];
    text[i] = 0;
    return text;
}
static void date(const char* name, const Clock* c) {
    printf("%s %d-%d-%d %02d:%02d:%02d\n",name,c->month,c->weekday,c->day,c->hour,c->minute,c->second);
}

int main(void) {
    HMODULE kernel = GetModuleHandleA("kernel32.dll"), crt = LoadLibraryA("ucrtbase.dll"), registry = LoadLibraryA("advapi32.dll");
    GET(kernel,DWORD (*)(Zone*),GetDynamicTimeZoneInformation)
    GET(kernel,DWORD (*)(Zone*),GetTimeZoneInformation)
    GET(kernel,BOOL (*)(WORD,Zone*,Zone*),GetTimeZoneInformationForYear)
    GET(kernel,BOOL (*)(const Zone*,const Clock*,Clock*),SystemTimeToTzSpecificLocalTime)
    GET(kernel,BOOL (*)(const Zone*,const Clock*,Clock*),TzSpecificLocalTimeToSystemTime)
    GET(kernel,BOOL (*)(const I*,Clock*),FileTimeToSystemTime)
    GET(kernel,BOOL (*)(const Clock*,I*),SystemTimeToFileTime)
    GET(kernel,BOOL (*)(const I*,I*),FileTimeToLocalFileTime)
    GET(kernel,BOOL (*)(const I*,I*),LocalFileTimeToFileTime)
    GET(kernel,void (*)(Clock*),GetLocalTime)
    GET(kernel,void (*)(Clock*),GetSystemTime)
    GET(kernel,const char* (*)(void),GetCommandLineA)
    GET(crt,int (*)(Tm*,const I*),_localtime64_s)
    GET(crt,I (*)(Tm*),_mktime64)
    GET(crt,size_t (*)(char*,size_t,const char*,const Tm*),strftime)
    GET(crt,int (*)(long*),_get_timezone)
    GET(crt,void (*)(void),_tzset)

    Zone zone, year;
    const DWORD state = GetDynamicTimeZoneInformation(&zone);
    if (!strcmp(GetCommandLineA(),"self child")) { printf("child %ld %s\n",zone.bias,plain(zone.key)); return 0; }
    printf("key %s\n",plain(zone.key));
    printf("standard %s\n",plain(zone.standard));
    printf("daylight %s\n",plain(zone.daylight));
    printf("state %lu bias %ld %ld %ld\n",state,zone.bias,zone.standard_bias,zone.daylight_bias);
    date("to standard",&zone.to_standard);
    date("to daylight",&zone.to_daylight);
    CHECK(GetTimeZoneInformation(&year) == state);

    // Local time is the system's by the bias in force, and file times too.
    Clock utc, local;
    I a, b, c;
    GetSystemTime(&utc);
    GetLocalTime(&local);
    CHECK(SystemTimeToFileTime(&utc,&a) && SystemTimeToFileTime(&local,&b));
    printf("now %+lld\n",(b-a+300000000+2000*600000000ll)/600000000-2000);
    CHECK(FileTimeToLocalFileTime(&a,&b) && LocalFileTimeToFileTime(&b,&c) && c == a);
    printf("files %+lld\n",(b-a)/600000000);

    // Every ten days, 1990 to 2030: Win32 by the rules of the year.
    for (I at = 631152000+43200; at < 1893456000; at += 864000) {
        const I ticks = (at+11644473600)*10000000;
        CHECK(FileTimeToSystemTime(&ticks,&utc) && SystemTimeToTzSpecificLocalTime(0,&utc,&local));
        CHECK(SystemTimeToFileTime(&local,&b));
        printf("w %lld %lld\n",at,(b-ticks)/600000000);
        CHECK(TzSpecificLocalTimeToSystemTime(0,&local,&utc) && SystemTimeToFileTime(&utc,&c) && c == ticks);
    }
    // The C runtime by today's rules, so only this year is compared.
    GetSystemTime(&utc);
    utc.month = utc.day = 1;
    utc.hour = utc.minute = utc.second = utc.ms = 0;
    CHECK(SystemTimeToFileTime(&utc,&a));
    const I first = a/10000000-11644473600;
    for (I at = first; at < first+365*86400; at += 6*3600) {
        Tm tm;
        char text[128];
        CHECK(!_localtime64_s(&tm,&at) && _mktime64(&tm) == at);
        tm.dst = -1; // the hour that comes twice is taken as standard time
        const I back = _mktime64(&tm);
        CHECK(back == at || (back == at+3600 && !tm.dst && !_localtime64_s(&tm,&at) && tm.dst == 1));
        CHECK(!_localtime64_s(&tm,&at));
        CHECK(strftime(text,sizeof text,"%Y-%m-%d %H:%M %z %Z",&tm));
        printf("c %lld %d %s\n",at,tm.dst,text);
    }
    long west = 1;
    _tzset();
    CHECK(!_get_timezone(&west));
    printf("timezone %ld\n",west);

    // The registry describes the same zone, and the others.
    GET(registry,LONG (*)(size_t,const char*,DWORD,DWORD,size_t*),RegOpenKeyExA)
    GET(registry,LONG (*)(size_t,const WCHAR*,DWORD,DWORD,size_t*),RegOpenKeyExW)
    GET(registry,LONG (*)(size_t,const char*,void*,DWORD*,void*,DWORD*),RegQueryValueExA)
    GET(registry,LONG (*)(size_t,void*,void*,void*,DWORD*,void*,void*,void*,void*,void*,void*,void*),RegQueryInfoKeyA)
    size_t root = 0, key = 0;
    struct { LONG bias, standard, daylight; Clock to_standard, to_daylight; } rules;
    DWORD size = sizeof rules, count = 0;
    CHECK(!RegOpenKeyExA(0x80000002,"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Time Zones",0,0x20019,&root));
    CHECK(!RegQueryInfoKeyA(root,0,0,0,&count,0,0,0,0,0,0,0) && count > 130);
    CHECK(!RegOpenKeyExW(root,zone.key,0,0x20019,&key) && !RegQueryValueExA(key,"TZI",0,0,&rules,&size) && size == 44);
    CHECK(rules.bias == zone.bias && rules.standard == zone.standard_bias && rules.daylight == zone.daylight_bias &&
          !memcmp(&rules.to_standard,&zone.to_standard,16) && !memcmp(&rules.to_daylight,&zone.to_daylight,16));
    char text[128];
    size = sizeof text;
    CHECK(!RegQueryValueExA(key,"Display",0,0,text,&size));
    printf("display %s\n",text);
    CHECK(!RegOpenKeyExA(0x80000002,"SYSTEM\\CurrentControlSet\\Control\\TimeZoneInformation",0,0x20019,&key));
    size = sizeof text;
    CHECK(!RegQueryValueExA(key,"TimeZoneKeyName",0,0,text,&size));
    printf("current %s\n",text);

    // Rules of another zone by its key: New York before and since 2007.
    static const WCHAR eastern[] = {'E','a','s','t','e','r','n',' ','S','t','a','n','d','a','r','d',' ','T','i','m','e',0};
    Zone other = {0};
    memcpy(other.key,eastern,sizeof eastern);
    CHECK(GetTimeZoneInformationForYear(2006,&other,&year));
    printf("bias %ld\n",year.bias);
    date("2006",&year.to_daylight);
    CHECK(GetTimeZoneInformationForYear(2007,&other,&year));
    date("2007",&year.to_daylight);
    other.disabled = 1;
    CHECK(GetTimeZoneInformationForYear(2007,&other,&year) && !year.to_daylight.month);
    other.key[0] = 'X';
    const BOOL known = GetTimeZoneInformationForYear(2007,&other,&year);
    printf("unknown %d %lu\n",known,GetLastError());

    // Children live in the same zone.
    GET(kernel,DWORD (*)(HMODULE,char*,DWORD),GetModuleFileNameA)
    GET(kernel,BOOL (*)(const char*,char*,void*,void*,BOOL,DWORD,void*,const char*,Startup*,Process*),CreateProcessA)
    char path[260], line[] = "self child";
    Startup startup = {.cb = sizeof startup};
    Process process;
    CHECK(GetModuleFileNameA(0,path,sizeof path));
    CHECK(CreateProcessA(path,line,0,0,1,0,0,0,&startup,&process) && !WaitForSingleObject(process.process,15000));
    return 0;
}
