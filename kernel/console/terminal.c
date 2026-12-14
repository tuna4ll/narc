#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#include "terminal.h"
#include "heap.h"
#include "mem.h"
#include "serial.h"
#include "cpu.h"

__asm__(".section .rodata\n"
        ".balign 4\n"
        "font_start:\n"
        ".incbin \"build/plexmono.font\"\n"
        "font_end:\n"
        ".previous\n");

extern uint8_t font_start[];
extern uint8_t font_end[];

#define FONT_MAGIC "NARCFNT1"
#define FONT_HEADER 20
#define MARGIN 24
#define TAB_WIDTH 8
#define CURSOR_WIDTH 2
#define CURSOR_RGB 0x0F62FE
#define DEFAULT_FG 7
#define DEFAULT_BG 0
#define EARLY_LOG_SIZE 8192
#define MAX_PARAMS 16
#define REPLACEMENT 0xFFFD

static const uint32_t palette[16] = {
    0x161616, 0xFA4D56, 0x42BE65, 0xF1C21B, 0x4589FF, 0xA56EFF, 0x33B1FF, 0xF4F4F4,
    0x6F6F6F, 0xFF8389, 0x6FDC8C, 0xFDDC69, 0x78A9FF, 0xBE95FF, 0x82CFFF, 0xFFFFFF,
};

struct cell {
    uint32_t cp;
    uint32_t fg;
    uint32_t bg;
};

static struct {
    uint32_t *fb;
    uint64_t pitch;
    struct boot_framebuffer format;
    const uint32_t *codepoints;
    const uint8_t *glyphs;
    uint32_t glyph_count;
    uint32_t glyph_w;
    uint32_t glyph_h;
    uint64_t x0;
    uint64_t y0;
    uint64_t cols;
    uint64_t rows;
    uint64_t col;
    uint64_t row;
    struct cell *cells;
    uint32_t fg;
    uint32_t bg;
    uint32_t cursor;
    int esc;
    uint32_t params[MAX_PARAMS];
    int param_count;
    bool private_mode;
    bool cursor_hidden;
    uint64_t saved_col;
    uint64_t saved_row;
    uint32_t saved_fg;
    uint32_t saved_bg;
    uint32_t utf8_cp;
    int utf8_left;
} term;

static char early_log[EARLY_LOG_SIZE];
static uint64_t early_len;

static uint32_t pack(uint32_t rgb) {
    const struct boot_framebuffer *f = &term.format;
    uint32_t r = (rgb >> 16) & 0xFF;
    uint32_t g = (rgb >> 8) & 0xFF;
    uint32_t b = rgb & 0xFF;

    return ((r >> (8 - f->red_mask_size)) << f->red_mask_shift)
         | ((g >> (8 - f->green_mask_size)) << f->green_mask_shift)
         | ((b >> (8 - f->blue_mask_size)) << f->blue_mask_shift);
}

static uint32_t blend(uint32_t fg, uint32_t bg, uint32_t a) {
    uint32_t out = 0;
    for (int shift = 0; shift <= 16; shift += 8) {
        uint32_t f = (fg >> shift) & 0xFF;
        uint32_t b = (bg >> shift) & 0xFF;
        out |= ((f * a + b * (255 - a)) / 255) << shift;
    }
    return out;
}

static const uint8_t *glyph_of(uint32_t cp) {
    uint32_t lo = 0;
    uint32_t hi = term.glyph_count;

    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (term.codepoints[mid] < cp)
            lo = mid + 1;
        else
            hi = mid;
    }

    if (lo < term.glyph_count && term.codepoints[lo] == cp)
        return term.glyphs + (uint64_t)lo * term.glyph_w * term.glyph_h;
    return cp == REPLACEMENT ? NULL : glyph_of(REPLACEMENT);
}

static bool block_covers(uint32_t cp, uint32_t x, uint32_t y) {
    switch (cp) {
    case 0x2580:
        return y < term.glyph_h / 2;
    case 0x2584:
        return y >= term.glyph_h / 2;
    case 0x2588:
        return true;
    case 0x258C:
        return x < term.glyph_w / 2;
    case 0x2590:
        return x >= term.glyph_w / 2;
    }
    return false;
}

static bool is_block(uint32_t cp) {
    return cp == 0x2580 || cp == 0x2584 || cp == 0x2588 || cp == 0x258C || cp == 0x2590;
}

static void draw_cell(uint64_t col, uint64_t row, bool cursor) {
    const struct cell *c = &term.cells[row * term.cols + col];
    uint32_t fg = pack(c->fg);
    uint32_t bg = pack(c->bg);
    bool block = is_block(c->cp);
    const uint8_t *glyph = block ? NULL : glyph_of(c->cp);
    uint32_t *line = term.fb + (term.y0 + row * term.glyph_h) * term.pitch + term.x0 + col * term.glyph_w;

    for (uint32_t y = 0; y < term.glyph_h; y++) {
        for (uint32_t x = 0; x < term.glyph_w; x++) {
            uint32_t px;

            if (cursor && x < CURSOR_WIDTH) {
                px = term.cursor;
            } else if (block) {
                px = block_covers(c->cp, x, y) ? fg : bg;
            } else {
                uint8_t a = glyph != NULL ? glyph[y * term.glyph_w + x] : 0;
                px = a == 0 ? bg : a == 255 ? fg : pack(blend(c->fg, c->bg, a));
            }
            line[x] = px;
        }
        line += term.pitch;
    }
}

static void draw_cursor(bool show) {
    if (term.cursor_hidden)
        show = false;
    uint64_t col = term.col < term.cols ? term.col : term.cols - 1;
    draw_cell(col, term.row, show);
}

static void clear_cells(struct cell *cells, uint64_t count) {
    for (uint64_t i = 0; i < count; i++)
        cells[i] = (struct cell){ ' ', palette[DEFAULT_FG], palette[DEFAULT_BG] };
}

static void redraw_rows(uint64_t from, uint64_t to) {
    for (uint64_t row = from; row < to; row++)
        for (uint64_t col = 0; col < term.cols; col++)
            draw_cell(col, row, false);
}

static void move_rows(uint64_t to, uint64_t from, uint64_t count) {
    memmove(term.cells + to * term.cols, term.cells + from * term.cols, count * term.cols * sizeof(struct cell));
}

static void erase(uint64_t row, uint64_t from, uint64_t to) {
    for (uint64_t col = from; col < to; col++) {
        term.cells[row * term.cols + col] = (struct cell){ ' ', term.fg, term.bg };
        draw_cell(col, row, false);
    }
}

static void scroll(void) {
    move_rows(0, 1, term.rows - 1);
    clear_cells(term.cells + (term.rows - 1) * term.cols, term.cols);
    redraw_rows(0, term.rows);
    term.row = term.rows - 1;
}

static void put(char c);

static void newline(void) {
    term.col = 0;
    term.row++;
    if (term.row == term.rows)
        scroll();
}

static bool load_font(void) {
    uint64_t size = font_end - font_start;
    if (size < FONT_HEADER || memcmp(font_start, FONT_MAGIC, 8) != 0)
        return false;

    const uint32_t *header = (const uint32_t *)(font_start + 8);
    uint64_t w = header[0];
    uint64_t h = header[1];
    uint64_t count = header[2];

    if (w == 0 || h == 0 || FONT_HEADER + count * (4 + w * h) > size)
        return false;

    term.glyph_w = w;
    term.glyph_h = h;
    term.glyph_count = count;
    term.codepoints = (const uint32_t *)(font_start + FONT_HEADER);
    term.glyphs = font_start + FONT_HEADER + count * 4;
    return true;
}

void terminal_init(const struct boot_framebuffer *fb) {
    if (fb == NULL || fb->bpp != 32 || fb->width <= 2 * MARGIN || fb->height <= 2 * MARGIN)
        return;
    if (!load_font())
        return;

    term.fb = fb->address;
    term.pitch = fb->pitch / 4;
    term.format = *fb;
    term.x0 = MARGIN;
    term.y0 = MARGIN;
    term.cols = (fb->width - 2 * MARGIN) / term.glyph_w;
    term.rows = (fb->height - 2 * MARGIN) / term.glyph_h;
    term.fg = palette[DEFAULT_FG];
    term.bg = palette[DEFAULT_BG];
    term.cursor = pack(CURSOR_RGB);

    struct cell *cells = kmalloc(term.cols * term.rows * sizeof(struct cell));
    if (cells == NULL)
        return;
    clear_cells(cells, term.cols * term.rows);
    term.cells = cells;

    uint32_t bg = pack(palette[DEFAULT_BG]);
    for (uint64_t y = 0; y < fb->height; y++)
        for (uint64_t x = 0; x < fb->width; x++)
            term.fb[y * term.pitch + x] = bg;

    draw_cursor(true);

    for (uint64_t i = 0; i < early_len; i++)
        put(early_log[i]);
}

static uint32_t color_256(uint32_t n) {
    static const uint8_t levels[6] = { 0, 95, 135, 175, 215, 255 };

    if (n < 16)
        return palette[n];
    if (n < 232) {
        n -= 16;
        return (uint32_t)levels[n / 36] << 16 | (uint32_t)levels[n / 6 % 6] << 8 | levels[n % 6];
    }
    uint32_t gray = 8 + (n - 232) * 10;
    return gray << 16 | gray << 8 | gray;
}

static int extended_color(int i, uint32_t *out) {
    if (i + 2 < term.param_count && term.params[i + 1] == 5) {
        *out = color_256(term.params[i + 2] & 0xFF);
        return i + 2;
    }
    if (i + 4 < term.param_count && term.params[i + 1] == 2) {
        *out = (term.params[i + 2] & 0xFF) << 16 | (term.params[i + 3] & 0xFF) << 8 | (term.params[i + 4] & 0xFF);
        return i + 4;
    }
    return term.param_count;
}

static void apply_sgr(void) {
    if (term.param_count == 0)
        term.params[term.param_count++] = 0;

    for (int i = 0; i < term.param_count; i++) {
        uint32_t p = term.params[i];

        if (p == 0) {
            term.fg = palette[DEFAULT_FG];
            term.bg = palette[DEFAULT_BG];
        } else if (p >= 30 && p <= 37) {
            term.fg = palette[p - 30];
        } else if (p >= 90 && p <= 97) {
            term.fg = palette[p - 90 + 8];
        } else if (p == 39) {
            term.fg = palette[DEFAULT_FG];
        } else if (p >= 40 && p <= 47) {
            term.bg = palette[p - 40];
        } else if (p >= 100 && p <= 107) {
            term.bg = palette[p - 100 + 8];
        } else if (p == 49) {
            term.bg = palette[DEFAULT_BG];
        } else if (p == 38) {
            i = extended_color(i, &term.fg);
        } else if (p == 48) {
            i = extended_color(i, &term.bg);
        }
    }
}

static uint64_t param(int i, uint64_t fallback) {
    return i < term.param_count && term.params[i] != 0 ? term.params[i] : fallback;
}

static uint64_t clamp(uint64_t value, uint64_t max) {
    return value < max ? value : max - 1;
}

static void move_to(uint64_t row, uint64_t col) {
    term.row = clamp(row, term.rows);
    term.col = clamp(col, term.cols);
}

static void save_cursor(void) {
    term.saved_row = term.row;
    term.saved_col = term.col;
    term.saved_fg = term.fg;
    term.saved_bg = term.bg;
}

static void restore_cursor(void) {
    move_to(term.saved_row, term.saved_col);
    term.fg = term.saved_fg;
    term.bg = term.saved_bg;
}

static void shift_line(uint64_t n, bool insert) {
    uint64_t col = clamp(term.col, term.cols);
    struct cell *line = term.cells + term.row * term.cols;
    uint64_t left = term.cols - col;
    if (n > left)
        n = left;

    if (insert)
        memmove(line + col + n, line + col, (left - n) * sizeof(struct cell));
    else
        memmove(line + col, line + col + n, (left - n) * sizeof(struct cell));

    uint64_t blank = insert ? col : term.cols - n;
    for (uint64_t i = 0; i < n; i++)
        line[blank + i] = (struct cell){ ' ', term.fg, term.bg };
    for (uint64_t c = col; c < term.cols; c++)
        draw_cell(c, term.row, false);
}

static void shift_rows(uint64_t n, bool insert) {
    uint64_t left = term.rows - term.row;
    if (n > left)
        n = left;

    if (insert)
        move_rows(term.row + n, term.row, left - n);
    else
        move_rows(term.row, term.row + n, left - n);

    uint64_t blank = insert ? term.row : term.rows - n;
    for (uint64_t r = blank; r < blank + n; r++)
        for (uint64_t c = 0; c < term.cols; c++)
            term.cells[r * term.cols + c] = (struct cell){ ' ', term.fg, term.bg };
    redraw_rows(term.row, term.rows);
    term.col = 0;
}

static void csi(char c) {
    uint64_t n = param(0, 1);
    uint64_t col = clamp(term.col, term.cols);

    if (term.private_mode) {
        if (param(0, 0) == 25 && (c == 'h' || c == 'l'))
            term.cursor_hidden = c == 'l';
        return;
    }

    switch (c) {
    case 'A':
        move_to(term.row > n ? term.row - n : 0, col);
        break;
    case 'B':
        move_to(term.row + n, col);
        break;
    case 'C':
        move_to(term.row, col + n);
        break;
    case 'D':
        move_to(term.row, col > n ? col - n : 0);
        break;
    case 'E':
        move_to(term.row + n, 0);
        break;
    case 'F':
        move_to(term.row > n ? term.row - n : 0, 0);
        break;
    case 'G':
    case '`':
        move_to(term.row, n - 1);
        break;
    case 'd':
        move_to(n - 1, col);
        break;
    case 'H':
    case 'f':
        move_to(param(0, 1) - 1, param(1, 1) - 1);
        break;
    case 'J':
        if (param(0, 0) == 0) {
            erase(term.row, col, term.cols);
            for (uint64_t r = term.row + 1; r < term.rows; r++)
                erase(r, 0, term.cols);
        } else if (param(0, 0) == 1) {
            for (uint64_t r = 0; r < term.row; r++)
                erase(r, 0, term.cols);
            erase(term.row, 0, col + 1);
        } else {
            for (uint64_t r = 0; r < term.rows; r++)
                erase(r, 0, term.cols);
        }
        break;
    case 'K':
        if (param(0, 0) == 0)
            erase(term.row, col, term.cols);
        else if (param(0, 0) == 1)
            erase(term.row, 0, col + 1);
        else
            erase(term.row, 0, term.cols);
        break;
    case 'X':
        erase(term.row, col, col + n < term.cols ? col + n : term.cols);
        break;
    case '@':
        shift_line(n, true);
        break;
    case 'P':
        shift_line(n, false);
        break;
    case 'L':
        shift_rows(n, true);
        break;
    case 'M':
        shift_rows(n, false);
        break;
    case 's':
        save_cursor();
        break;
    case 'u':
        restore_cursor();
        break;
    case 'm':
        apply_sgr();
        break;
    }
}

static void esc(char c) {
    if (c == '7') {
        save_cursor();
    } else if (c == '8') {
        restore_cursor();
    } else if (c == 'M') {
        if (term.row > 0)
            term.row--;
        else
            shift_rows(1, true);
    } else if (c == 'c') {
        term.fg = palette[DEFAULT_FG];
        term.bg = palette[DEFAULT_BG];
        term.cursor_hidden = false;
        for (uint64_t r = 0; r < term.rows; r++)
            erase(r, 0, term.cols);
        move_to(0, 0);
    }
}

static bool escape(char c) {
    if (term.esc == 0) {
        if (c != '\033')
            return false;
        term.esc = 1;
        return true;
    }

    if (term.esc == 1) {
        term.esc = 0;
        if (c == '[') {
            term.esc = 2;
            term.param_count = 0;
            term.private_mode = false;
            return true;
        }
        draw_cursor(false);
        esc(c);
        draw_cursor(true);
        return true;
    }

    if (c == '?' && term.param_count == 0) {
        term.private_mode = true;
    } else if (c >= '0' && c <= '9') {
        if (term.param_count == 0)
            term.params[term.param_count++] = 0;
        uint32_t *p = &term.params[term.param_count - 1];
        if (*p < 10000)
            *p = *p * 10 + (c - '0');
    } else if (c == ';') {
        if (term.param_count == 0)
            term.params[term.param_count++] = 0;
        if (term.param_count < MAX_PARAMS)
            term.params[term.param_count++] = 0;
    } else {
        term.esc = 0;
        draw_cursor(false);
        csi(c);
        draw_cursor(true);
    }
    return true;
}

static void put_codepoint(uint32_t cp) {
    if (term.col == term.cols)
        newline();

    term.cells[term.row * term.cols + term.col] = (struct cell){ cp, term.fg, term.bg };
    draw_cell(term.col, term.row, false);
    term.col++;
}

static bool decode_utf8(uint8_t b, uint32_t *cp) {
    if (term.utf8_left > 0 && (b & 0xC0) == 0x80) {
        term.utf8_cp = term.utf8_cp << 6 | (b & 0x3F);
        if (--term.utf8_left > 0)
            return false;
        *cp = term.utf8_cp;
        return true;
    }

    bool broken = term.utf8_left > 0;
    term.utf8_left = 0;
    if (broken)
        put_codepoint(REPLACEMENT);

    if ((b & 0xE0) == 0xC0) {
        term.utf8_cp = b & 0x1F;
        term.utf8_left = 1;
    } else if ((b & 0xF0) == 0xE0) {
        term.utf8_cp = b & 0x0F;
        term.utf8_left = 2;
    } else if ((b & 0xF8) == 0xF0) {
        term.utf8_cp = b & 0x07;
        term.utf8_left = 3;
    } else {
        *cp = REPLACEMENT;
        return true;
    }
    return false;
}

static void put(char c) {
    uint8_t b = (uint8_t)c;

    if (b >= 0x80) {
        term.esc = 0;
        uint32_t cp;
        draw_cursor(false);
        if (decode_utf8(b, &cp))
            put_codepoint(cp);
        draw_cursor(true);
        return;
    }

    if (term.utf8_left > 0) {
        term.utf8_left = 0;
        draw_cursor(false);
        put_codepoint(REPLACEMENT);
        draw_cursor(true);
    }

    if (escape(c))
        return;

    draw_cursor(false);

    switch (c) {
    case '\n':
        newline();
        break;
    case '\r':
        term.col = 0;
        break;
    case '\b':
        if (term.col > 0)
            term.col--;
        break;
    case '\t':
        term.col = (term.col / TAB_WIDTH + 1) * TAB_WIDTH;
        if (term.col > term.cols)
            term.col = term.cols;
        break;
    default:
        if (b >= 0x20 && b != 0x7F)
            put_codepoint(b);
        break;
    }

    draw_cursor(true);
}

void terminal_size(uint64_t *cols, uint64_t *rows) {
    *cols = term.cols;
    *rows = term.rows;
}

void terminal_putchar(char c) {
    uint64_t flags = irq_save();

    serial_putchar(c);
    if (term.cells != NULL)
        put(c);
    else if (early_len < EARLY_LOG_SIZE)
        early_log[early_len++] = c;

    irq_restore(flags);
}
