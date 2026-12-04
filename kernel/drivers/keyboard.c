#include <stdbool.h>
#include <stdint.h>
#include "io.h"
#include "pic.h"
#include "keyboard.h"
#include "tty.h"

#define SCANCODE_EXTENDED 0xE0
#define SCANCODE_RELEASED 0x80
#define SCANCODE_LSHIFT 0x2A
#define SCANCODE_RSHIFT 0x36
#define SCANCODE_CTRL 0x1D
#define SCANCODE_ENTER 0x1C

// us layout indexed by set 1 scancode
static const char keymap[] =
    "\0\033" "1234567890-=\x7f\t" "qwertyuiop[]\r\0" "asdfghjkl;'`\0\\" "zxcvbnm,./\0*\0 ";
static const char keymap_shift[] =
    "\0\033" "!@#$%^&*()_+\x7f\t" "QWERTYUIOP{}\r\0" "ASDFGHJKL:\"~\0|" "ZXCVBNM<>?\0*\0 ";

// extended keys send the same escape sequences as the linux console
static const struct {
    uint8_t code;
    const char *seq;
} extended_keys[] = {
    { 0x48, "\033[A" }, { 0x50, "\033[B" }, { 0x4D, "\033[C" }, { 0x4B, "\033[D" },
    { 0x47, "\033[1~" }, { 0x4F, "\033[4~" }, { 0x52, "\033[2~" }, { 0x53, "\033[3~" },
    { 0x49, "\033[5~" }, { 0x51, "\033[6~" }, { SCANCODE_ENTER, "\r" },
};

static bool shift = false;
static bool ctrl = false;
static bool extended = false;

static void send(const char *s) {
    while (*s)
        tty_input(*s++);
}

static void handle_scancode(uint8_t code) {
    if (code == SCANCODE_EXTENDED) {
        extended = true;
        return;
    }

    bool was_extended = extended;
    extended = false;

    bool released = code & SCANCODE_RELEASED;
    code &= ~SCANCODE_RELEASED;

    // right ctrl is the extended version of left ctrl
    if (code == SCANCODE_CTRL) {
        ctrl = !released;
        return;
    }

    if (!was_extended && (code == SCANCODE_LSHIFT || code == SCANCODE_RSHIFT)) {
        shift = !released;
        return;
    }

    if (released)
        return;

    if (was_extended) {
        for (uint64_t i = 0; i < sizeof(extended_keys) / sizeof(extended_keys[0]); i++)
            if (extended_keys[i].code == code)
                send(extended_keys[i].seq);
        return;
    }

    if (code >= sizeof(keymap) - 1)
        return;

    char c = shift ? keymap_shift[code] : keymap[code];
    if (c == '\0')
        return;

    // ctrl turns a letter or one of [\] into its control code
    if (ctrl) {
        char base = keymap[code];
        if (base >= 'a' && base <= 'z')
            base -= 'a' - 'A';
        if (base < '@' || base > '_')
            return;
        c = base & 0x1F;
    }

    tty_input(c);
}

void keyboard_handle_irq(void) {
    handle_scancode(inb(0x60));

    pic_send_eoi(1);
}
