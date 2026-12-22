// Independent byte-range oracle. No target C library or compiler built-ins.
typedef unsigned short W;
#define API __declspec(dllimport)
#define PAIR(s) API int is##s(int); API int isw##s(W)
PAIR(alnum);
PAIR(alpha);
PAIR(blank);
PAIR(cntrl);
PAIR(digit);
PAIR(graph);
PAIR(lower);
PAIR(print);
PAIR(punct);
PAIR(space);
PAIR(upper);
PAIR(xdigit);
API int _isctype(int,int);
API int __isascii(int);
API int __toascii(int);
API int __iscsym(int);
API int __iscsymf(int);
API int iswascii(W);
API int iswctype(W,W);
API W wctype(const char*);
API W wctrans(const char*);
API W towctrans(W,W);
API W towlower(W);
API W towupper(W);
API int tolower(int);
API int toupper(int);
API int puts(const char*);
API char* setlocale(int,const char*);
#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)
#define BOTH(kind,yes) do { \
    CHECK(!!is##kind(i)==(yes)); \
    if (i>=0 && i<128) { \
        CHECK(!!isw##kind((W)i)==(yes)); \
        CHECK(!!iswctype((W)i,wctype(#kind))==(yes)); \
    } \
} while(0)

int main(void) {
    for (int i=-1; i<=255; ++i) {
        const int upper=i>='A'&&i<='Z', lower=i>='a'&&i<='z';
        const int digit=i>='0'&&i<='9', alpha=upper||lower;
        const int printable=i>=32&&i<=126, graphical=printable&&i!=32;
        const int hex=digit||(i>='a'&&i<='f')||(i>='A'&&i<='F');
        BOTH(digit,digit);
        BOTH(xdigit,hex);
        BOTH(upper,upper);
        BOTH(lower,lower);
        BOTH(alpha,alpha);
        BOTH(alnum,alpha||digit);
        BOTH(cntrl,(i>=0 && i<32)||i==127);
        BOTH(graph,graphical);
        BOTH(print,printable);
        BOTH(punct,graphical&&!alpha&&!digit);
        BOTH(space,i==' '||(i>='\b'+1&&i<='\r'));
        CHECK(!!isblank(i)==(i==' '||i=='\t'));
        CHECK(!!__isascii(i)==(i>=0&&i<128) && __toascii(i)==(i&127));
        CHECK(!!__iscsym(i)==(alpha||digit||i=='_') && !!__iscsymf(i)==(alpha||i=='_'));
        CHECK(toupper(i)==(lower ? i-32 : i) && tolower(i)==(upper ? i+32 : i));
    }
    CHECK(_isctype('B',1)==1 && !_isctype('b',1) && _isctype('b',2)==2);
    CHECK(_isctype('3',4)==4 && _isctype('a',128)==128 && !_isctype('x',128));
    CHECK(_isctype('\n',8|32)==40 && _isctype('!',16)==16 && _isctype(' ',64)==64);
    CHECK(!wctype("ALPHA") && !wctype("not-a-property") && !iswctype('A',0));
    CHECK(iswalpha(0x732b) && iswalnum(0x0663) && iswdigit(0x0663) && iswspace(0x3000));
    CHECK(iswupper(0x03a9) && iswlower(0x03c9) && !iswascii(0x03a9) && iswascii(0x7f));
    CHECK(iswblank('\t') && !iswblank('\n') && iswpunct(0x3002));
    CHECK(!iswalpha(0xd800) && !iswalpha(0xffff) && towupper(0xffff)==0xffff);
    // The C locale converts only the ASCII letters.
    CHECK(towlower(0x03a9)==0x03a9 && towupper(0x044f)==0x044f && towctrans(0x042f,wctrans("tolower"))==0x042f);
    CHECK(setlocale(0,"en-US"));
    CHECK(towlower(0x03a9)==0x03c9 && towupper(0x044f)==0x042f && towupper(0x00df)==0x00df);
    CHECK(wctrans("toupper") && wctrans("tolower") && !wctrans("bad"));
    CHECK(towctrans('q',wctrans("toupper"))=='Q' && towctrans(0x042f,wctrans("tolower"))==0x044f);
    return puts("CRT byte and UTF-16 classification OK") < 0 ? 111 : 0;
}
