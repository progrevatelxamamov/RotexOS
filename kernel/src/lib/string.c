/*
 * RotexOS - String, Memory, and Formatted Output Library
 */

#include <rotex/string.h>
#include <mm/heap.h>

void *memchr(const void *s, int c, size_t n) {
    const uint8_t *p = (const uint8_t *)s;
    uint8_t ch = (uint8_t)c;
    for (size_t i = 0; i < n; i++) {
        if (p[i] == ch) {
            return (void *)(p + i);
        }
    }
    return NULL;
}

size_t strlen(const char *s) {
    if (!s) return 0;
    size_t len = 0;
    while (s[len] != '\0') {
        len++;
    }
    return len;
}

size_t strnlen(const char *s, size_t maxlen) {
    if (!s) return 0;
    size_t len = 0;
    while (len < maxlen && s[len] != '\0') {
        len++;
    }
    return len;
}

int strcmp(const char *s1, const char *s2) {
    while (*s1 && (*s1 == *s2)) {
        s1++;
        s2++;
    }
    return (unsigned char)*s1 - (unsigned char)*s2;
}

int strncmp(const char *s1, const char *s2, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned char c1 = (unsigned char)s1[i];
        unsigned char c2 = (unsigned char)s2[i];
        if (c1 != c2) return c1 - c2;
        if (c1 == '\0') return 0;
    }
    return 0;
}

static inline unsigned char to_lower_ascii(unsigned char c) {
    return (c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c;
}

int strcasecmp(const char *s1, const char *s2) {
    while (*s1 && (to_lower_ascii((unsigned char)*s1) == to_lower_ascii((unsigned char)*s2))) {
        s1++;
        s2++;
    }
    return to_lower_ascii((unsigned char)*s1) - to_lower_ascii((unsigned char)*s2);
}

int strncasecmp(const char *s1, const char *s2, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned char c1 = to_lower_ascii((unsigned char)s1[i]);
        unsigned char c2 = to_lower_ascii((unsigned char)s2[i]);
        if (c1 != c2) return c1 - c2;
        if (c1 == '\0') return 0;
    }
    return 0;
}

char *strcpy(char *dest, const char *src) {
    char *d = dest;
    while ((*d++ = *src++) != '\0') {}
    return dest;
}

char *strncpy(char *dest, const char *src, size_t n) {
    size_t i = 0;
    for (; i < n && src[i] != '\0'; i++) {
        dest[i] = src[i];
    }
    for (; i < n; i++) {
        dest[i] = '\0';
    }
    return dest;
}

size_t strlcpy(char *dest, const char *src, size_t size) {
    size_t src_len = strlen(src);
    if (size > 0) {
        size_t copy_len = (src_len >= size) ? (size - 1) : src_len;
        memcpy(dest, src, copy_len);
        dest[copy_len] = '\0';
    }
    return src_len;
}

size_t strlcat(char *dest, const char *src, size_t size) {
    size_t dlen = strnlen(dest, size);
    size_t slen = strlen(src);
    if (dlen == size) return size + slen;
    if (slen < size - dlen) {
        memcpy(dest + dlen, src, slen + 1);
    } else {
        memcpy(dest + dlen, src, size - dlen - 1);
        dest[size - 1] = '\0';
    }
    return dlen + slen;
}

char *strchr(const char *s, int c) {
    char ch = (char)c;
    while (*s) {
        if (*s == ch) return (char *)s;
        s++;
    }
    return (ch == '\0') ? (char *)s : NULL;
}

char *strrchr(const char *s, int c) {
    const char *last = NULL;
    char ch = (char)c;
    while (*s) {
        if (*s == ch) last = s;
        s++;
    }
    return (ch == '\0') ? (char *)s : (char *)last;
}

char *strstr(const char *haystack, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0) return (char *)haystack;
    for (; *haystack; haystack++) {
        if (*haystack == *needle && strncmp(haystack, needle, nlen) == 0) {
            return (char *)haystack;
        }
    }
    return NULL;
}

char *kstrdup(const char *s) {
    if (!s) return NULL;
    size_t len = strlen(s) + 1;
    char *copy = kmalloc(len);
    if (copy) memcpy(copy, s, len);
    return copy;
}

char *kstrndup(const char *s, size_t max_len) {
    if (!s) return NULL;
    size_t len = strnlen(s, max_len);
    char *copy = kmalloc(len + 1);
    if (copy) {
        memcpy(copy, s, len);
        copy[len] = '\0';
    }
    return copy;
}

static void fmt_emit(char *buf, size_t size, size_t *idx, char c) {
    if (buf && *idx + 1 < size) {
        buf[*idx] = c;
    }
    (*idx)++;
}

static void fmt_uint(char *buf, size_t size, size_t *idx,
                     uint64_t val, uint32_t base, bool upper,
                     int width, char pad_char, bool neg_prefix, bool hex_prefix) {
    char tmp[65];
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    int pos = 0;

    if (val == 0) {
        tmp[pos++] = '0';
    } else {
        while (val > 0) {
            tmp[pos++] = digits[val % base];
            val /= base;
        }
    }

    int prefix_len = (neg_prefix ? 1 : 0) + (hex_prefix ? 2 : 0);
    int pad = width - (pos + prefix_len);

    if (pad_char != '0') {
        while (pad-- > 0) fmt_emit(buf, size, idx, ' ');
    }
    if (neg_prefix) fmt_emit(buf, size, idx, '-');
    if (hex_prefix) {
        fmt_emit(buf, size, idx, '0');
        fmt_emit(buf, size, idx, upper ? 'X' : 'x');
    }
    if (pad_char == '0') {
        while (pad-- > 0) fmt_emit(buf, size, idx, '0');
    }
    while (pos > 0) {
        fmt_emit(buf, size, idx, tmp[--pos]);
    }
}

int vsnprintf(char *buf, size_t size, const char *fmt, va_list ap) {
    size_t idx = 0;

    while (*fmt) {
        if (*fmt != '%') {
            fmt_emit(buf, size, &idx, *fmt++);
            continue;
        }
        fmt++; /* skip '%' */

        char pad_char = ' ';
        bool alt_form = false;
        while (*fmt == '0' || *fmt == '#' || *fmt == '-' || *fmt == ' ') {
            if (*fmt == '0') pad_char = '0';
            if (*fmt == '#') alt_form = true;
            fmt++;
        }

        int width = 0;
        while (*fmt >= '0' && *fmt <= '9') {
            width = width * 10 + (*fmt - '0');
            fmt++;
        }

        int precision = -1;
        if (*fmt == '.') {
            fmt++;
            if (*fmt == '*') {
                precision = va_arg(ap, int);
                fmt++;
            } else {
                precision = 0;
                while (*fmt >= '0' && *fmt <= '9') {
                    precision = precision * 10 + (*fmt - '0');
                    fmt++;
                }
            }
        }

        int length = 0; /* 0=int, 1=long, 2=long long / size_t */
        if (*fmt == 'l') {
            fmt++;
            length = 1;
            if (*fmt == 'l') {
                fmt++;
                length = 2;
            }
        } else if (*fmt == 'z') {
            fmt++;
            length = 2;
        } else if (*fmt == 'h') {
            fmt++;
            if (*fmt == 'h') fmt++;
        }

        char spec = *fmt ? *fmt++ : '\0';
        switch (spec) {
            case 'c': {
                char c = (char)va_arg(ap, int);
                fmt_emit(buf, size, &idx, c);
                break;
            }
            case 's': {
                const char *s = va_arg(ap, const char *);
                if (!s) s = "(null)";
                size_t slen = (precision >= 0) ? strnlen(s, (size_t)precision) : strlen(s);
                int pad = width - (int)slen;
                while (pad-- > 0) fmt_emit(buf, size, &idx, ' ');
                for (size_t i = 0; i < slen; i++) {
                    fmt_emit(buf, size, &idx, s[i]);
                }
                break;
            }
            case 'd':
            case 'i': {
                int64_t val = (length >= 1) ? va_arg(ap, int64_t) : (int64_t)va_arg(ap, int);
                bool neg = val < 0;
                uint64_t uval = neg ? (uint64_t)(-(val + 1)) + 1ULL : (uint64_t)val;
                fmt_uint(buf, size, &idx, uval, 10, false, width, pad_char, neg, false);
                break;
            }
            case 'u': {
                uint64_t uval = (length >= 1) ? va_arg(ap, uint64_t) : (uint64_t)va_arg(ap, unsigned int);
                fmt_uint(buf, size, &idx, uval, 10, false, width, pad_char, false, false);
                break;
            }
            case 'x':
            case 'X': {
                uint64_t uval = (length >= 1) ? va_arg(ap, uint64_t) : (uint64_t)va_arg(ap, unsigned int);
                fmt_uint(buf, size, &idx, uval, 16, (spec == 'X'), width, pad_char, false, alt_form);
                break;
            }
            case 'p': {
                uint64_t ptr = (uint64_t)va_arg(ap, void *);
                fmt_uint(buf, size, &idx, ptr, 16, false, 18, '0', false, true);
                break;
            }
            case '%':
                fmt_emit(buf, size, &idx, '%');
                break;
            default:
                fmt_emit(buf, size, &idx, '%');
                if (spec) fmt_emit(buf, size, &idx, spec);
                break;
        }
    }

    if (buf && size > 0) {
        buf[(idx < size) ? idx : (size - 1)] = '\0';
    }
    return (int)idx;
}

int snprintf(char *buf, size_t size, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int ret = vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return ret;
}
