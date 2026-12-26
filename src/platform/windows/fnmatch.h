#pragma once
#include <cstring>

#define FNM_PATHNAME 1
#define FNM_NOESCAPE 2
#define FNM_PERIOD 4
#define FNM_NOMATCH 1

// Match shell wildcards without allowing * or ? to cross a path separator
// when FNM_PATHNAME is set.
inline int fnmatch(const char* pattern, const char* name, int flags) {
    const char* star = nullptr;
    const char* retry = nullptr;
    auto atom = [&](const char*& p, char c) {
        if (*p == '?') { ++p; return true; }
        if (*p == '[') {
            const char* q = p + 1;
            bool negate = *q == '!' || *q == '^';
            if (negate) ++q;
            bool match = false;
            if (*q == ']') { match = c == ']'; ++q; }
            while (*q && *q != ']') {
                char lo = *q++;
                char hi = lo;
                if (*q == '-' && q[1] && q[1] != ']') { hi = q[1]; q += 2; }
                if (c >= lo && c <= hi) match = true;
            }
            if (*q == ']') { p = q + 1; return negate ? !match : match; }
        }
        if (*p == '\\' && !(flags & FNM_NOESCAPE) && p[1]) ++p;
        return *p++ == c;
    };
    for (;;) {
        if (*pattern == '*') {
            while (*pattern == '*') ++pattern;
            star = pattern;
            retry = name;
            continue;
        }
        if (!*pattern && !*name) return 0;
        if (*pattern && *name && (!(flags & FNM_PATHNAME) || *name != '/' || *pattern == '/')) {
            const char* next = pattern;
            if (atom(next, *name)) { pattern = next; ++name; continue; }
        }
        if (star && *retry && (!(flags & FNM_PATHNAME) || *retry != '/')) {
            name = ++retry;
            pattern = star;
            continue;
        }
        return FNM_NOMATCH;
    }
}
