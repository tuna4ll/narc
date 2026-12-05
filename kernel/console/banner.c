#include <stdint.h>

#include "banner.h"
#include "kprint.h"
#include "terminal.h"
#include "pmm.h"
#include "pit.h"
#include "rtc.h"

#define ART_WIDTH 56
#define ART_ROWS 28
#define INFO_TOP 8
#define HALF_BLOCK "\xE2\x96\x80"

static const char *const art_top[ART_ROWS] = {
    "00000000000000000000000000000888800000000000000000000000",
    "00000000000000000000000088888888888880000000000000000000",
    "00008880000000000083338888888888888888833338000000000000",
    "00000877800000000833888888888888333888833333800000000000",
    "00008778000000000838888888888333333388888333800000000000",
    "00877788800000000888888833333333333388888888000000000000",
    "0000887777f000000088833383333338f83333888888800000000000",
    "000000077f8000000088833f8833333f888333388888800000000000",
    "00000778000000000088833388888333333333338888800000000000",
    "00000088898800000008333338888333333333333888000000000000",
    "000000009933333b8008338888888888833333338880000000000000",
    "000000000008383383300833333333333333388ff800000000000000",
    "00000000083333333008f8ff88333333338fffffff88800000000000",
    "000000000833333388fffff8f833333338f8ff8ffffffff000000000",
    "0000000088333338ffff8fff8fbbbbbbbfff8fff88ffffff80000000",
    "00000000f888fffff888fff8f88bbbbbffff8ffff8ffffffff800000",
    "000000008ffffffffffffffff888338ff8ff8fff8ffff8ffffff8000",
    "0000000008ffffffffff8fffffff8ff8ffff8ff8fff8fffffffff000",
    "000000000008ff88ffff8fff8f88f8ffffff8f8ff888fffffffff000",
    "00000000000088888ff8fff8fffffffffffff883333338ffffff8000",
    "00000008888333fffffff88ff88ffffffffff8833333338fff8f8000",
    "0000008333333338ffffffffffffffff8fffff8333383388ffff8000",
    "000008333333333338ffffffffffff8ffffff83333333338fff83000",
    "0000083333333383338ffffffffffffffff83333333333338f838000",
    "00000033333333333338ffffffff8fffff8333333333333388000000",
    "0000000833333333333fff8888008fffff3333333333333800000000",
    "00000000083333333888000000000008ff8333333333338000000000",
    "00000000000888880000000000000000000083333338000000000000",
};

static const char *const art_bottom[ART_ROWS] = {
    "00000000000000000000000008888888888880000000000000000000",
    "00000000000000000008888888888888888888888880000000000000",
    "00008778000000000833388888888888888888333333800000000000",
    "00000877000000000838888888888883333888883333800000000000",
    "00087780000000000088888888883333333388888833800000000000",
    "00077777ff8000000888888333333333333338888888000000000000",
    "0000000877f000000888833f8833333f883333888888800000000000",
    "00000877880000000088833f8833333f883333338888800000000000",
    "00000880000000000088333338888333333333333888800000000000",
    "00000008993338800008333388888883333333333888000000000000",
    "000000008883333bb380833383333388333333388800000000000000",
    "0000000000833333888008833333333333338ffff880000000000000",
    "0000000008333333808f88fff833333338fffff8ff8fff8000000000",
    "00000000083333338ff8f88f8fb333338ff8f8fffffffff800000000",
    "00000000f833338ff88fffff8f8bbbbb8ff88ffffffffffff8000000",
    "000000008ffffffffff8fff8f8f33338ffff8ffffff8fffffff80000",
    "0000000008fffffff8ffff8ff88838ff8ffffffffff88ff8fffff000",
    "00000000008fffff8fff88fffff8ff8fffff8fffff8ffffffffff000",
    "0000000000000008ffffffffffffffffffff8f8f33338ffffffff000",
    "0000000000088ffffff8ff8ff8fffffffffff883333333fffff88000",
    "000000033333333fffffff8f88888fffff8ffff83883333ff8ff8000",
    "00000883333333338fff8ffffffffff8ffffff333333333fffff8000",
    "0000033333333333338ffffffffff8ffffff8333333333338ff33000",
    "0000083333333333333fffffffff8ffffff33333333333333f880000",
    "00000083333333333338ffffffff8fffff3333333333333380000000",
    "0000000083333333338f8800000008ffff8333333333333800000000",
    "00000000008333333800000000000000088833333333380000000000",
    "00000000000000000000000000000000000008888880000000000000",
};

#define LABEL "\033[94m%-9s\033[0m"

static const uint32_t art_rgb[16] = {
    [0] = 0x161616, [3] = 0xA0622D, [7] = 0xC6C6C6, [8] = 0x525252,
    [9] = 0xFA4D56, [11] = 0xF1C21B, [15] = 0xF4F4F4,
};

static void put_str(const char *s) {
    while (*s)
        terminal_putchar(*s++);
}

static void put_colors(int fg, int bg) {
    uint32_t f = art_rgb[fg];
    uint32_t b = art_rgb[bg];
    kprint_plain("\033[38;2;%u;%u;%u;48;2;%u;%u;%um", f >> 16, (f >> 8) & 0xFF, f & 0xFF, b >> 16, (b >> 8) & 0xFF, b & 0xFF);
}

static int hex(char c) {
    return c <= '9' ? c - '0' : c - 'a' + 10;
}

static void put_blocks(const char *bg) {
    for (int i = 0; i < 8; i++) {
        put_str(bg);
        terminal_putchar('0' + i);
        put_str("m   ");
    }
    put_str("\033[0m");
}

static void info(int line, const struct boot_info *boot, const struct rtc_time *now) {
    uint64_t usable = pmm_get_usable_bytes() >> 20;
    uint64_t free = (pmm_get_free_pages() * PAGE_SIZE) >> 20;

    switch (line) {
    case 0:
        kprint_plain("\033[94mnarcito\033[0m@\033[94mnarc\033[0m");
        break;
    case 1:
        kprint_plain("\033[90m------------\033[0m");
        break;
    case 2:
        kprint_plain(LABEL "narc x86_64", "kernel");
        break;
    case 3:
        kprint_plain(LABEL "gcc %s", "compiler", __VERSION__);
        break;
    case 4:
        kprint_plain(LABEL "%lu MiB / %lu MiB", "memory", usable - free, usable);
        break;
    case 5:
        kprint_plain(LABEL "%lux%lu", "display", boot->framebuffer.width, boot->framebuffer.height);
        break;
    case 6:
        kprint_plain(LABEL "%04u-%02u-%02u %02u:%02u", "date", now->year, now->month, now->day, now->hour, now->minute);
        break;
    case 7:
        kprint_plain(LABEL "%lu ms", "uptime", pit_uptime_us() / 1000);
        break;
    case 8:
        kprint_plain(LABEL "/bin/hello", "init");
        break;
    case 10:
        put_blocks("\033[4");
        break;
    case 11:
        put_blocks("\033[10");
        break;
    }
}

void banner_print(const struct boot_info *boot) {
    struct rtc_time now;
    rtc_read(&now);

    terminal_putchar('\n');
    for (int row = 0; row < ART_ROWS; row++) {
        int fg = -1;
        int bg = -1;

        for (int col = 0; col < ART_WIDTH; col++) {
            int top = hex(art_top[row][col]);
            int bottom = hex(art_bottom[row][col]);

            if (top == 0 && bottom == 0) {
                if (fg != -1)
                    put_str("\033[0m");
                fg = bg = -1;
                terminal_putchar(' ');
                continue;
            }
            if (top != fg || bottom != bg) {
                put_colors(top, bottom);
                fg = top;
                bg = bottom;
            }
            put_str(HALF_BLOCK);
        }
        put_str("\033[0m");

        put_str("    ");
        info(row - INFO_TOP, boot, &now);
        terminal_putchar('\n');
    }
    terminal_putchar('\n');
}
