#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define MAX_SPARKS 1500
#define MAX_COLS 256
#define MAX_ROWS 128

struct spark {
    float x, y, vx, vy;
    int life, max, color;
    int rocket;
};

struct cell {
    char ch;
    int color;
};

static struct spark sparks[MAX_SPARKS];
static struct cell now[MAX_ROWS][MAX_COLS], shown[MAX_ROWS][MAX_COLS];
static int cols = 80, rows = 25;
static char out[1 << 18];
static int used;

static const int colors[][3] = {
    { 255, 80, 80 }, { 255, 200, 60 }, { 90, 220, 255 },
    { 140, 255, 120 }, { 255, 120, 230 }, { 255, 255, 255 },
};

static float frand(void) {
    return rand() / (float)RAND_MAX;
}

static void flush(void) {
    // the tty can take less than we give it
    for (int done = 0; done < used;) {
        int n = write(1, out + done, used - done);
        if (n <= 0)
            break;
        done += n;
    }
    used = 0;
}

static void put(const char *s) {
    int n = strlen(s);
    if (used + n > (int)sizeof(out))
        flush();
    memcpy(out + used, s, n);
    used += n;
}

static void quit(int sig) {
    (void)sig;
    static const char reset[] = "\033[0m\033[2J\033[H\033[?25h";
    write(1, reset, sizeof(reset) - 1);
    _exit(0);
}

static struct spark *spare(void) {
    for (int i = 0; i < MAX_SPARKS; i++)
        if (sparks[i].life <= 0)
            return &sparks[i];
    return NULL;
}

static void launch(void) {
    struct spark *s = spare();
    if (!s)
        return;
    s->x = cols * (0.15f + 0.7f * frand());
    s->y = rows - 1;
    s->vx = (frand() - 0.5f) * 0.4f;
    s->vy = -(0.9f + 0.5f * frand()) * rows / 25.0f;
    s->life = s->max = 12 + rand() % 8;
    s->color = rand() % 6;
    s->rocket = 1;
}

static void burst(struct spark *r) {
    int count = 60 + rand() % 60;
    int color = rand() % 6;
    float speed = 0.6f + frand() * 0.8f;
    for (int i = 0; i < count; i++) {
        struct spark *s = spare();
        if (!s)
            return;
        // a point in a ring, no sin and cos needed
        float dx, dy, d;
        do {
            dx = frand() * 2 - 1;
            dy = frand() * 2 - 1;
            d = dx * dx + dy * dy;
        } while (d > 1 || d < 0.5f);
        s->x = r->x;
        s->y = r->y;
        // cells are twice as tall as wide
        s->vx = dx * speed * 2;
        s->vy = dy * speed;
        s->life = s->max = 18 + rand() % 14;
        s->color = rand() % 5 ? color : rand() % 6;
        s->rocket = 0;
    }
}

static void step(void) {
    for (int i = 0; i < MAX_SPARKS; i++) {
        struct spark *s = &sparks[i];
        if (s->life <= 0)
            continue;
        s->x += s->vx;
        s->y += s->vy;
        if (s->rocket) {
            s->vy += 0.04f;
            if (--s->life <= 0 || s->vy > -0.15f) {
                s->life = 0;
                burst(s);
            }
        } else {
            s->vx *= 0.94f;
            s->vy = s->vy * 0.94f + 0.03f;
            s->life--;
        }
        if (s->x < 0 || s->x >= cols || s->y >= rows)
            s->life = 0;
    }
}

static void text(int row, const char *s, int color) {
    int col = (cols - (int)strlen(s)) / 2;
    for (int i = 0; s[i] && col + i < cols; i++)
        if (col + i >= 0 && row >= 0 && row < rows && s[i] != ' ')
            now[row][col + i] = (struct cell){ s[i], color };
}

static void draw(int year, int tick) {
    memset(now, 0, sizeof(now));

    for (int i = 0; i < MAX_SPARKS; i++) {
        struct spark *s = &sparks[i];
        int x = s->x, y = s->y;
        if (s->life <= 0 || y < 0 || y >= rows)
            continue;
        float left = s->life / (float)s->max;
        char ch = s->rocket ? '|' : left > 0.7f ? '@' : left > 0.45f ? '*' : left > 0.2f ? '+' : '.';
        // brightness in the low bits, color above
        int shade = s->rocket ? 9 : 2 + (int)(left * 8);
        now[y][x] = (struct cell){ ch, s->color * 16 + shade };
    }

    char line[64];
    snprintf(line, sizeof(line), "happy new year %d", year);
    text(rows / 2 - 1, line, ((tick / 6) % 6) * 16 + 10);
    text(rows / 2 + 1, "narc", 5 * 16 + 6);

    put("\033[H");
    int at_row = -1, at_col = -1, color = -1;
    char buf[64];
    for (int y = 0; y < rows; y++) {
        for (int x = 0; x < cols; x++) {
            struct cell c = now[y][x];
            if (c.ch == shown[y][x].ch && c.color == shown[y][x].color)
                continue;
            if (y != at_row || x != at_col) {
                snprintf(buf, sizeof(buf), "\033[%d;%dH", y + 1, x + 1);
                put(buf);
            }
            if (c.ch && c.color != color) {
                const int *rgb = colors[c.color / 16];
                int shade = c.color % 16;
                snprintf(buf, sizeof(buf), "\033[38;2;%d;%d;%dm",
                         rgb[0] * shade / 10, rgb[1] * shade / 10, rgb[2] * shade / 10);
                put(buf);
                color = c.color;
            }
            buf[0] = c.ch ? c.ch : ' ';
            buf[1] = 0;
            put(buf);
            at_row = y;
            at_col = x + 1;
            shown[y][x] = c;
        }
    }
    flush();
}

int main(void) {
    struct winsize ws;
    if (ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_col && ws.ws_row) {
        cols = ws.ws_col < MAX_COLS ? ws.ws_col : MAX_COLS;
        rows = ws.ws_row < MAX_ROWS ? ws.ws_row : MAX_ROWS;
    }

    time_t t = time(NULL);
    struct tm *tm = gmtime(&t);
    // late december already counts as the next one
    int year = tm->tm_year + 1900 + (tm->tm_mon == 11);

    srand(t);
    signal(SIGINT, quit);
    signal(SIGTERM, quit);
    put("\033[0m\033[?25l\033[2J");

    struct timespec frame = { 0, 50 * 1000 * 1000 };
    for (int tick = 0;; tick++) {
        if (rand() % 12 == 0)
            launch();
        step();
        draw(year, tick);
        nanosleep(&frame, NULL);
    }
}
