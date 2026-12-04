#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#include "terminal.h"
#include "heap.h"
#include "mem.h"
#include "serial.h"

__asm__(".section .rodata\n"
        ".balign 4\n"
        "font_start:\n"
        ".incbin \"build/default8x16.psfu\"\n"
        "font_end:\n"
        ".previous\n");

extern uint8_t font_start[];
extern uint8_t font_end[];

#define PSF2_MAGIC 0x864AB572
#define DEFAULT_ATTR 0x07
#define MAX_PARAMS 8
#define TAB_WIDTH 8
#define CURSOR_LINES 2
#define EARLY_LOG_SIZE 8192

struct psf2_header {
    uint32_t magic;
    uint32_t version;
    uint32_t header_size;
    uint32_t flags;
    uint32_t glyph_count;
    uint32_t glyph_size;
    uint32_t height;
    uint32_t width;
};

static struct {
    uint32_t *fb;
    uint64_t pitch;
    uint32_t palette[16];
    const uint8_t *glyphs;
    uint32_t glyph_count;
    uint32_t glyph_size;
    uint32_t glyph_w;
    uint32_t glyph_h;
    uint64_t cols;
    uint64_t rows;
    uint64_t col;
    uint64_t row;
    char *cells;
    uint8_t *attrs;
    uint8_t attr;
    int esc;
    uint32_t params[MAX_PARAMS];
    int param_count;
} term;

static const uint32_t vga_colors[16] = {
    0x000000, 0xAA0000, 0x00AA00, 0xAA5500, 0x0000AA, 0xAA00AA, 0x00AAAA, 0xAAAAAA,
    0x555555, 0xFF5555, 0x55FF55, 0xFFFF55, 0x5555FF, 0xFF55FF, 0x55FFFF, 0xFFFFFF,
};

static char early_log[EARLY_LOG_SIZE];
static uint64_t early_len;

static uint32_t pack(const struct boot_framebuffer *fb, uint32_t rgb) {
    uint32_t r = (rgb >> 16) & 0xFF;
    uint32_t g = (rgb >> 8) & 0xFF;
    uint32_t b = rgb & 0xFF;

    return ((r >> (8 - fb->red_mask_size)) << fb->red_mask_shift)
         | ((g >> (8 - fb->green_mask_size)) << fb->green_mask_shift)
         | ((b >> (8 - fb->blue_mask_size)) << fb->blue_mask_shift);
}

static void draw_cell(uint64_t col, uint64_t row, bool cursor) {
    uint8_t c = (uint8_t)term.cells[row * term.cols + col];
    uint8_t attr = term.attrs[row * term.cols + col];
    uint32_t fg = term.palette[attr & 0x0F];
    uint32_t bg = term.palette[attr >> 4];
    const uint8_t *glyph = term.glyphs + (c < term.glyph_count ? c : '?') * term.glyph_size;
    uint32_t bytes_per_line = (term.glyph_w + 7) / 8;
    uint32_t *line = term.fb + row * term.glyph_h * term.pitch + col * term.glyph_w;

    for (uint32_t y = 0; y < term.glyph_h; y++) {
        bool under = cursor && y >= term.glyph_h - CURSOR_LINES;

        for (uint32_t x = 0; x < term.glyph_w; x++) {
            bool set = glyph[y * bytes_per_line + x / 8] & (0x80 >> (x % 8));
            line[x] = set || under ? fg : bg;
        }
        line += term.pitch;
    }
}

static void draw_cursor(bool show) {
    uint64_t col = term.col < term.cols ? term.col : term.cols - 1;
    draw_cell(col, term.row, show);
}

static void scroll(void) {
    memmove(term.cells, term.cells + term.cols, (term.rows - 1) * term.cols);
    memset(term.cells + (term.rows - 1) * term.cols, ' ', term.cols);
    memmove(term.attrs, term.attrs + term.cols, (term.rows - 1) * term.cols);
    memset(term.attrs + (term.rows - 1) * term.cols, DEFAULT_ATTR, term.cols);

    for (uint64_t row = 0; row < term.rows; row++)
        for (uint64_t col = 0; col < term.cols; col++)
            draw_cell(col, row, false);

    term.row = term.rows - 1;
}

static void put(char c);

static void newline(void) {
    term.col = 0;
    term.row++;
    if (term.row == term.rows)
        scroll();
}

void terminal_init(const struct boot_framebuffer *fb) {
    const struct psf2_header *font = (const struct psf2_header *)font_start;

    if (fb == NULL || fb->bpp != 32 || fb->width == 0 || fb->height == 0)
        return;
    if ((uint64_t)(font_end - font_start) < sizeof(*font) || font->magic != PSF2_MAGIC)
        return;
    if (font->header_size + (uint64_t)font->glyph_count * font->glyph_size > (uint64_t)(font_end - font_start))
        return;

    term.fb = fb->address;
    term.pitch = fb->pitch / 4;
    for (int i = 0; i < 16; i++)
        term.palette[i] = pack(fb, vga_colors[i]);
    term.attr = DEFAULT_ATTR;
    term.glyphs = font_start + font->header_size;
    term.glyph_count = font->glyph_count;
    term.glyph_size = font->glyph_size;
    term.glyph_w = font->width;
    term.glyph_h = font->height;
    term.cols = fb->width / font->width;
    term.rows = fb->height / font->height;

    term.attrs = kmalloc(term.cols * term.rows);
    char *cells = kmalloc(term.cols * term.rows);
    if (term.attrs == NULL || cells == NULL) {
        kfree(term.attrs);
        kfree(cells);
        return;
    }
    memset(cells, ' ', term.cols * term.rows);
    memset(term.attrs, DEFAULT_ATTR, term.cols * term.rows);
    term.cells = cells;

    for (uint64_t y = 0; y < fb->height; y++)
        for (uint64_t x = 0; x < fb->width; x++)
            term.fb[y * term.pitch + x] = term.palette[0];

    draw_cursor(true);

    for (uint64_t i = 0; i < early_len; i++)
        put(early_log[i]);
}

static uint64_t irq_save(void) {
    uint64_t flags;
    __asm__ volatile ("pushfq\n pop %0\n cli" : "=r"(flags) : : "memory");
    return flags;
}

static void irq_restore(uint64_t flags) {
    if (flags & 0x200)
        __asm__ volatile ("sti" : : : "memory");
}

static void apply_sgr(void) {
    if (term.param_count == 0)
        term.params[term.param_count++] = 0;

    for (int i = 0; i < term.param_count; i++) {
        uint32_t p = term.params[i];

        if (p == 0)
            term.attr = DEFAULT_ATTR;
        else if (p >= 30 && p <= 37)
            term.attr = (term.attr & 0xF0) | (p - 30);
        else if (p == 39)
            term.attr = (term.attr & 0xF0) | (DEFAULT_ATTR & 0x0F);
        else if (p >= 90 && p <= 97)
            term.attr = (term.attr & 0xF0) | (p - 90 + 8);
        else if (p >= 40 && p <= 47)
            term.attr = (term.attr & 0x0F) | (p - 40) << 4;
        else if (p == 49)
            term.attr = (term.attr & 0x0F) | (DEFAULT_ATTR & 0xF0);
        else if (p >= 100 && p <= 107)
            term.attr = (term.attr & 0x0F) | (p - 100 + 8) << 4;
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
        term.esc = c == '[' ? 2 : 0;
        term.param_count = 0;
        return true;
    }

    if (c >= '0' && c <= '9') {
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
        if (c == 'm')
            apply_sgr();
        term.esc = 0;
    }
    return true;
}

static void put(char c) {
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
        if (term.col == term.cols)
            newline();
        term.cells[term.row * term.cols + term.col] = c;
        term.attrs[term.row * term.cols + term.col] = term.attr;
        draw_cell(term.col, term.row, false);
        term.col++;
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
