// C locale adapter for the static GCC 14 C++ library on x86-64 krnl.
#include <ctype.h>
#include <langinfo.h>
#include <locale.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>
#include <errno.h>
#include <stdio.h>
#include <time.h>

extern "C" {
char __libc_single_threaded = 1;
size_t __ctype_get_mb_cur_max() { return 4; }
locale_t __newlocale(int, const char *name, locale_t) {
    if (strcmp(name, "C") && strcmp(name, "POSIX"))
        return nullptr;
    static __locale_struct data{};
    static unsigned short flags[384];
    static int lower[384], upper[384];
    if (!data.__ctype_b) {
        for (int i = -128; i < 256; ++i) {
            unsigned c = (unsigned char)i;
            bool digit = c >= '0' && c <= '9';
            bool small = c >= 'a' && c <= 'z';
            bool capital = c >= 'A' && c <= 'Z';
            bool alpha = small || capital;
            bool graph = c >= 33 && c <= 126;
            flags[i + 128] = (digit ? _ISdigit : 0) | (small ? _ISlower : 0) | (capital ? _ISupper : 0) |
                             (alpha ? _ISalpha : 0) | (digit || alpha ? _ISalnum : 0) | (graph ? _ISgraph : 0) |
                             (graph || c == 32 ? _ISprint : 0) | (c == 32 || c == 9 ? _ISblank : 0) |
                             (c < 32 || c == 127 ? _IScntrl : 0) | (graph && !alpha && !digit ? _ISpunct : 0) |
                             (c == 32 || (c >= 9 && c <= 13) ? _ISspace : 0) |
                             (digit || (small && c <= 'f') || (capital && c <= 'F') ? _ISxdigit : 0);
            lower[i + 128] = capital ? c + 32 : c;
            upper[i + 128] = small ? c - 32 : c;
        }
        data.__ctype_b = flags + 128;
        data.__ctype_tolower = lower + 128;
        data.__ctype_toupper = upper + 128;
    }
    return &data;
}
locale_t __uselocale(locale_t) { return __newlocale(0, "C", nullptr); }
locale_t __duplocale(locale_t l) { return l; }
void __freelocale(locale_t) {}
char *__nl_langinfo_l(nl_item item, locale_t) {
    if (item == CODESET)
        return (char *)"UTF-8";
    if (item == RADIXCHAR)
        return (char *)".";
    static wchar_t empty[8];
    return (char *)empty;
}
long __isoc23_strtol(const char *p, char **end, int base) { return strtol(p, end, base); }
unsigned long __isoc23_strtoul(const char *p, char **end, int base) { return strtoul(p, end, base); }
double __strtod_l(const char *p, char **end, locale_t) { return strtod(p, end); }
float __strtof_l(const char *p, char **end, locale_t) { return strtof(p, end); }
long double strtold_l(const char *p, char **end, locale_t) noexcept { return strtold(p, end); }
char *gettext(const char *s) { return const_cast<char *>(s); }
char *dgettext(const char *, const char *s) { return gettext(s); }
char *secure_getenv(const char *key) noexcept { return getenv(key); }
char *strerror_r(int e, char *, size_t) noexcept { return strerror(e); }
int wcscmp(const wchar_t *a, const wchar_t *b) noexcept {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return (*a > *b) - (*a < *b);
}
wchar_t *wmemcpy(wchar_t *d, const wchar_t *s, size_t n) noexcept { return (wchar_t *)memcpy(d, s, 4 * n); }
wchar_t *wmemmove(wchar_t *d, const wchar_t *s, size_t n) noexcept { return (wchar_t *)memmove(d, s, 4 * n); }
wchar_t *wmemset(wchar_t *d, wchar_t c, size_t n) noexcept {
    for (size_t i = 0; i < n; ++i)
        d[i] = c;
    return d;
}
wchar_t *find_wide(const wchar_t *, wchar_t, size_t) asm("wmemchr");
wchar_t *find_wide(const wchar_t *p, wchar_t c, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (p[i] == c)
            return const_cast<wchar_t *>(p + i);
    return nullptr;
}
int __strcoll_l(const char *a, const char *b, locale_t) { return strcmp(a, b); }
int __wcscoll_l(const wchar_t *a, const wchar_t *b, locale_t) { return wcscmp(a, b); }
wint_t __towlower_l(wint_t c, locale_t l) { return c < 128 ? l->__ctype_tolower[c] : c; }
wint_t __towupper_l(wint_t c, locale_t l) { return c < 128 ? l->__ctype_toupper[c] : c; }
wctype_t __wctype_l(const char *name, locale_t) {
    static const char *names[] = {"upper", "lower", "alpha", "digit", "xdigit", "space",
                                  "print", "graph", "blank", "cntrl", "punct",  "alnum"};
    for (int i = 0; i < 12; i++)
        if (!strcmp(name, names[i]))
            return _ISbit(i);
    return 0;
}
int __iswctype_l(wint_t c, wctype_t mask, locale_t l) { return c < 128 && (l->__ctype_b[c] & mask); }
long syscall(long, ...) {
    errno = ENOSYS;
    return -1;
}
int _dl_find_object(void *, void *) { return -1; }
}
extern "C" {
size_t __strftime_l(char *d, size_t n, const char *f, const tm *t, locale_t) { return strftime(d, n, f, t); }
size_t __strxfrm_l(char *d, const char *p, size_t n, locale_t) {
    size_t len = strlen(p);
    if (n)
        memcpy(d, p, len < n ? len + 1 : n);
    return len;
}
size_t __wcsxfrm_l(wchar_t *d, const wchar_t *p, size_t n, locale_t) {
    size_t len = wcslen(p);
    if (n)
        wmemcpy(d, p, len < n ? len + 1 : n);
    return len;
}
size_t __wcsftime_l(wchar_t *, size_t, const wchar_t *, const tm *, locale_t) { return 0; }
char *bind_textdomain_codeset(const char *, const char *) { return nullptr; }
wint_t getwc(FILE *) { return WEOF; }
wint_t putwc(wchar_t, FILE *) { return WEOF; }
wint_t ungetwc(wint_t, FILE *) { return WEOF; }
void *iconv_open(const char *, const char *) {
    errno = EINVAL;
    return (void *)-1;
}
int iconv_close(void *) {
    errno = EBADF;
    return -1;
}
size_t iconv(void *, char **, size_t *, char **, size_t *) {
    errno = EBADF;
    return -1;
}
size_t mbsnrtowcs(wchar_t *, const char **, size_t, size_t, mbstate_t *) noexcept {
    errno = ENOSYS;
    return -1;
}
size_t wcsnrtombs(char *, const wchar_t **, size_t, size_t, mbstate_t *) noexcept {
    errno = ENOSYS;
    return -1;
}
}
