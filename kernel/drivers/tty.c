#include <stdbool.h>
#include <stdint.h>

#include "tty.h"
#include "terminal.h"
#include "process.h"
#include "vmm.h"
#include "mem.h"
#include "errno.h"
#include "cpu.h"

#define TCGETS     0x5401
#define TCSETS     0x5402
#define TCSETSW    0x5403
#define TCSETSF    0x5404
#define TIOCSCTTY  0x540E
#define TIOCGPGRP  0x540F
#define TIOCSPGRP  0x5410
#define TIOCGWINSZ 0x5413
#define TIOCSWINSZ 0x5414

#define ICRNL  0000400
#define OPOST  0000001
#define ONLCR  0000004
#define CS8    0000060
#define CREAD  0000200
#define B38400 0000017
#define ISIG   0000001
#define ICANON 0000002
#define ECHO   0000010
#define ECHOE  0000020
#define ECHOK  0000040
#define TOSTOP 0000400
#define ECHOCTL 0001000
#define ECHOKE 0004000
#define IEXTEN 0100000

#define VINTR  0
#define VQUIT  1
#define VERASE 2
#define VKILL  3
#define VEOF   4
#define VTIME  5
#define VMIN   6
#define VSTART 8
#define VSTOP  9
#define VSUSP  10
#define VWERASE 14
#define NCCS   19

#define LINE_MAX 256
#define INPUT_SIZE 1024

// the linux kernel layout which is the start of the libc termios
struct termios {
    uint32_t c_iflag;
    uint32_t c_oflag;
    uint32_t c_cflag;
    uint32_t c_lflag;
    uint8_t c_line;
    uint8_t c_cc[NCCS];
};

struct winsize {
    uint16_t ws_row;
    uint16_t ws_col;
    uint16_t ws_xpixel;
    uint16_t ws_ypixel;
};

static struct termios termios = {
    .c_iflag = ICRNL,
    .c_oflag = OPOST | ONLCR,
    .c_cflag = B38400 | CS8 | CREAD,
    .c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | ECHOKE | IEXTEN,
    .c_cc = {
        [VINTR] = 0x03, [VQUIT] = 0x1C, [VERASE] = 0x7F, [VKILL] = 0x15,
        [VEOF] = 0x04, [VTIME] = 0, [VMIN] = 1, [VSTART] = 0x11,
        [VSTOP] = 0x13, [VSUSP] = 0x1A, [VWERASE] = 0x17,
    },
};

// canonical mode edits the line here and moves it to input on enter
static char line[LINE_MAX];
static uint32_t line_len;

static char input[INPUT_SIZE];
static uint32_t input_head;
static uint32_t input_tail;

// a ^D on an empty line makes the next read return 0
static bool eof_pending;

// the session that owns the terminal and its group in front, zero when nobody does
static int session;
static int foreground;

static bool lflag(uint32_t flag) {
    return termios.c_lflag & flag;
}

// a background group is stopped when it touches the terminal
static int64_t check_foreground(int sig) {
    struct process *p = process_current();
    if (session == 0 || p->sid != session || p->pgid == foreground)
        return 0;
    if (signal_ignored(p, sig) || (p->sig_mask & SIG_BIT(sig)))
        return sig == SIGTTIN ? -EIO : 0;
    if (process_group_orphaned(p->pgid))
        return -EIO;
    process_signal_group(p->pgid, sig);
    return VFS_RESTART;
}

int64_t tty_check_write(void) {
    return lflag(TOSTOP) ? check_foreground(SIGTTOU) : 0;
}

// the session leader is gone so whoever was in front loses the terminal
void tty_release(int sid) {
    if (session != sid)
        return;
    int group = foreground;
    session = foreground = 0;
    process_signal_group(group, SIGHUP);
    process_signal_group(group, SIGCONT);
}

static void echo(char c) {
    if (!lflag(ECHO))
        return;

    // control chars show as ^X like linux
    if (lflag(ECHOCTL) && (uint8_t)c < 0x20 && c != '\n' && c != '\t') {
        terminal_putchar('^');
        terminal_putchar(c + '@');
        return;
    }
    terminal_putchar(c);
}

static void push_input(char c) {
    if (input_head - input_tail < INPUT_SIZE)
        input[input_head++ % INPUT_SIZE] = c;
}

static void flush_line(void) {
    for (uint32_t i = 0; i < line_len; i++)
        push_input(line[i]);
    line_len = 0;
}

static void erase_char(void) {
    if (line_len == 0)
        return;

    // a control char was echoed as two cells
    char c = line[--line_len];
    int cells = lflag(ECHOCTL) && (uint8_t)c < 0x20 && c != '\t' ? 2 : 1;

    if (lflag(ECHO) && lflag(ECHOE))
        for (int i = 0; i < cells; i++) {
            terminal_putchar('\b');
            terminal_putchar(' ');
            terminal_putchar('\b');
        }
}

static void canonical(char c) {
    if (c == (char)termios.c_cc[VERASE] || c == '\b') {
        erase_char();
    } else if (c == (char)termios.c_cc[VWERASE] && lflag(IEXTEN)) {
        while (line_len > 0 && line[line_len - 1] == ' ')
            erase_char();
        while (line_len > 0 && line[line_len - 1] != ' ')
            erase_char();
    } else if (c == (char)termios.c_cc[VKILL]) {
        while (line_len > 0)
            erase_char();
    } else if (c == (char)termios.c_cc[VEOF]) {
        if (line_len == 0)
            eof_pending = true;
        flush_line();
    } else if (c == '\n') {
        echo(c);
        if (line_len < LINE_MAX)
            line[line_len++] = c;
        flush_line();
    } else if (line_len < LINE_MAX - 1) {
        echo(c);
        line[line_len++] = c;
    }
}

void tty_input(char c) {
    if ((termios.c_iflag & ICRNL) && c == '\r')
        c = '\n';

    int sig = 0;
    if (c == (char)termios.c_cc[VINTR])
        sig = SIGINT;
    else if (c == (char)termios.c_cc[VQUIT])
        sig = SIGQUIT;
    else if (c == (char)termios.c_cc[VSUSP])
        sig = SIGTSTP;

    if (lflag(ISIG) && sig != 0 && c != '\0') {
        echo(c);
        line_len = 0;
        input_tail = input_head;
        if (foreground != 0)
            process_signal_group(foreground, sig);
        return;
    }

    if (lflag(ICANON)) {
        canonical(c);
    } else {
        echo(c);
        push_input(c);
    }
    process_wake_readers();
}

int tty_poll(void) {
    bool readable = input_head != input_tail || (lflag(ICANON) ? eof_pending : termios.c_cc[VMIN] == 0);
    return POLLOUT | (readable ? POLLIN : 0);
}

int64_t tty_read(char *buf, uint64_t len) {
    if (len == 0)
        return 0;
    int64_t err = check_foreground(SIGTTIN);
    if (err < 0)
        return err;

    uint64_t flags = irq_save();
    int64_t n = 0;

    if (input_head == input_tail) {
        if (lflag(ICANON) && eof_pending)
            eof_pending = false;
        else if (lflag(ICANON) || termios.c_cc[VMIN] > 0)
            n = VFS_AGAIN;
        irq_restore(flags);
        return n;
    }

    // a canonical read gives back at most one line
    while ((uint64_t)n < len && input_tail != input_head) {
        char c = input[input_tail++ % INPUT_SIZE];
        buf[n++] = c;
        if (lflag(ICANON) && c == '\n')
            break;
    }

    irq_restore(flags);
    return n;
}

int64_t tty_ioctl(uint64_t request, uint64_t arg) {
    if (request == TCGETS) {
        if (!vmm_user_ok(arg, sizeof(termios), true))
            return -EFAULT;
        memcpy((void *)arg, &termios, sizeof(termios));
        return 0;
    }

    if (request == TCSETS || request == TCSETSW || request == TCSETSF) {
        if (!vmm_user_ok(arg, sizeof(termios), false))
            return -EFAULT;
        int64_t err = check_foreground(SIGTTOU);
        if (err < 0)
            return err;

        uint64_t flags = irq_save();
        bool was_canonical = lflag(ICANON);
        memcpy(&termios, (const void *)arg, sizeof(termios));
        if (request == TCSETSF) {
            input_tail = input_head;
            line_len = 0;
        }
        // half typed text is not lost when leaving canonical mode
        if (was_canonical && !lflag(ICANON))
            flush_line();
        irq_restore(flags);
        return 0;
    }

    struct process *p = process_current();
    if (request == TIOCSCTTY) {
        if (session == p->sid)
            return 0;
        // an argument of one takes the terminal from another session
        if (p->pid != p->sid || (session != 0 && arg != 1))
            return -EPERM;
        session = p->sid;
        foreground = p->pgid;
        return 0;
    }

    if (request == TIOCGPGRP || request == TIOCSPGRP) {
        bool set = request == TIOCSPGRP;
        if (!vmm_user_ok(arg, sizeof(int), !set))
            return -EFAULT;
        if (session == 0 || p->sid != session)
            return -ENOTTY;
        if (!set) {
            *(int *)arg = foreground;
            return 0;
        }

        int64_t err = check_foreground(SIGTTOU);
        if (err < 0)
            return err;
        int group = *(const int *)arg;
        if (group <= 0)
            return -EINVAL;
        if (!process_group_in_session(group, session))
            return -EPERM;
        foreground = group;
        return 0;
    }

    if (request == TIOCGWINSZ) {
        if (!vmm_user_ok(arg, sizeof(struct winsize), true))
            return -EFAULT;

        uint64_t cols, rows;
        terminal_size(&cols, &rows);
        struct winsize ws = { .ws_row = rows, .ws_col = cols };
        memcpy((void *)arg, &ws, sizeof(ws));
        return 0;
    }

    // the screen size is fixed so a new size is ignored
    if (request == TIOCSWINSZ)
        return 0;

    return -EINVAL;
}
