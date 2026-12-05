#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>

#include "kprint.h"
#include "terminal.h"
#include "cpu.h"
#include "pit.h"
#include "serial.h"

#define COLOR_PREFIX "\033[94m"
#define COLOR_PANIC "\033[91m"
#define COLOR_RESET "\033[0m"
#define PREFIX_WIDTH 10

static bool line_start = true;
static bool in_prefix = false;
static bool skip_space = false;
static bool plain = false;
static int prefix_len;

static void put_raw(const char *s) {
    while (*s)
        terminal_putchar(*s++);
}

static void put_stamp(void) {
    char stamp[] = "[    0.000000] ";
    uint64_t us = pit_uptime_us();
    uint64_t secs = us / 1000000;
    uint64_t micros = us % 1000000;

    for (int i = 12; i >= 7; i--, micros /= 10)
        stamp[i] = '0' + micros % 10;
    for (int i = 5; i >= 1; i--, secs /= 10) {
        stamp[i] = '0' + secs % 10;
        if (secs < 10)
            break;
    }

    for (const char *c = stamp; *c; c++)
        serial_putchar(*c);
}

static void end_prefix(void) {
    in_prefix = false;
    put_raw(COLOR_RESET);
}

static void put(char c) {
    if (plain) {
        terminal_putchar(c);
        return;
    }

    if (line_start) {
        line_start = false;
        put_stamp();
        put_raw(COLOR_PREFIX);
        in_prefix = true;
        prefix_len = 0;
    }

    if (skip_space) {
        skip_space = false;
        if (c == ' ')
            return;
    }

    if (in_prefix && c == ':') {
        end_prefix();
        for (int i = prefix_len; i < PREFIX_WIDTH; i++)
            terminal_putchar(' ');
        skip_space = true;
        return;
    }

    if (in_prefix && (c == ' ' || c == '\n'))
        end_prefix();
    else if (in_prefix)
        prefix_len++;

    terminal_putchar(c);
    if (c == '\n')
        line_start = true;
}

static void put_padded(const char *s, int len, int width, bool left, char pad) {
    if (!left)
        for (int i = len; i < width; i++)
            put(pad);
    for (int i = 0; i < len; i++)
        put(s[i]);
    if (left)
        for (int i = len; i < width; i++)
            put(' ');
}

static void put_number(uint64_t n, unsigned base, bool upper, bool negative,
                       int width, bool left, char pad) {
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char buf[21];
    int i = sizeof(buf);

    do {
        buf[--i] = digits[n % base];
        n /= base;
    } while (n > 0);

    if (negative) {
        if (pad == '0') {
            put('-');
            width--;
        } else {
            buf[--i] = '-';
        }
    }

    put_padded(&buf[i], sizeof(buf) - i, width, left, pad);
}

static void vkprint(const char *fmt, va_list ap) {
    for (; *fmt; fmt++) {
        if (*fmt != '%') {
            put(*fmt);
            continue;
        }
        fmt++;

        bool left = false;
        char pad = ' ';
        for (;; fmt++) {
            if (*fmt == '-')
                left = true;
            else if (*fmt == '0')
                pad = '0';
            else
                break;
        }
        if (left)
            pad = ' ';

        int width = 0;
        while (*fmt >= '0' && *fmt <= '9')
            width = width * 10 + (*fmt++ - '0');

        bool is_long = false;
        while (*fmt == 'l' || *fmt == 'z') {
            is_long = true;
            fmt++;
        }

        switch (*fmt) {
        case 'd':
        case 'i': {
            int64_t v = is_long ? va_arg(ap, int64_t) : va_arg(ap, int);
            uint64_t u = v < 0 ? -(uint64_t)v : (uint64_t)v;
            put_number(u, 10, false, v < 0, width, left, pad);
            break;
        }
        case 'u':
        case 'x':
        case 'X': {
            uint64_t v = is_long ? va_arg(ap, uint64_t) : va_arg(ap, unsigned);
            put_number(v, *fmt == 'u' ? 10 : 16, *fmt == 'X', false, width, left, pad);
            break;
        }
        case 'p':
            put('0');
            put('x');
            put_number((uintptr_t)va_arg(ap, void *), 16, false, false, 16, false, '0');
            break;
        case 's': {
            const char *s = va_arg(ap, const char *);
            if (!s)
                s = "(null)";
            int len = 0;
            while (s[len])
                len++;
            put_padded(s, len, width, left, ' ');
            break;
        }
        case 'c': {
            char c = (char)va_arg(ap, int);
            put_padded(&c, 1, width, left, ' ');
            break;
        }
        case '%':
            put('%');
            break;
        case '\0':
            fmt--;
            break;
        default:
            put('%');
            put(*fmt);
            break;
        }
    }
}

void kprint(const char *fmt, ...) {
    uint64_t flags = irq_save();
    va_list ap;
    va_start(ap, fmt);
    vkprint(fmt, ap);
    va_end(ap);
    irq_restore(flags);
}

void kprint_plain(const char *fmt, ...) {
    va_list ap;
    uint64_t flags = irq_save();
    va_start(ap, fmt);
    plain = true;
    vkprint(fmt, ap);
    plain = false;
    va_end(ap);
    irq_restore(flags);
}

void panic(const char *fmt, ...) {
    static bool panicking = false;

    __asm__ volatile ("cli");

    if (!panicking) {
        panicking = true;

        va_list ap;
        va_start(ap, fmt);
        kprint("\npanic: " COLOR_PANIC);
        vkprint(fmt, ap);
        kprint(COLOR_RESET "\n");
        va_end(ap);
    }

    khalt();
}
