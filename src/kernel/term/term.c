#include "term/term.h"
#include "term/printf.h"
#include "term/psf2.h"
#include "term/grubfb.h"
#include "tty/tty.h"                                 // tty_input_seq(): replies to terminal queries

#define MAX_COLS 256
#define MAX_ROWS 128
#define CF_REV   1
#define CF_BOLD  2

static int gfx;

struct cell { uint8_t ch, fg, bg, flags; };

static const uint32_t palette[16] = {                // the classic VGA colors, 0x00RRGGBB
    0x000000, 0xAA0000, 0x00AA00, 0xAA5500, 0x0000AA, 0xAA00AA, 0x00AAAA, 0xAAAAAA,
    0x555555, 0xFF5555, 0x55FF55, 0xFFFF55, 0x5555FF, 0xFF55FF, 0x55FFFF, 0xFFFFFF,
};

static psf2_font_t font;
static int font_ready;
static struct cell cells[MAX_ROWS * MAX_COLS];       // the screen contents, drawn from here when needed
static int cols = 80, rows = 25;
static int cw = 8, ch = 16;                          // glyph size in pixels
static int cx, cy;                                   // cursor position, in cells
static int top, bot;                                 // scroll region, inclusive
static uint8_t cur_fg = 7, cur_bg = 0, cur_flags;
static int wrap_pending;                             // the cursor sits after the last column: the next glyph wraps
static int saved_x, saved_y;
static uint8_t saved_fg = 7, saved_bg, saved_flags;
static int cursor_on = 1, cursor_drawn, batch;

/* parser state */
enum { S_NORM, S_ESC, S_CSI, S_OSC, S_SKIP1 };
static int st;
static int params[8], nparams, priv;
static int utf8_left;

static struct cell *cell_at(int c, int r) { return &cells[r * MAX_COLS + c]; }
static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

// term.c, near the top
static inline void sp_out(uint16_t p, uint8_t v) { asm volatile("outb %0, %1" :: "a"(v), "Nd"(p)); }
static inline uint8_t sp_in(uint16_t p) { uint8_t v; asm volatile("inb %1, %0" : "=a"(v) : "Nd"(p)); return v; }

void serial_init(void)
{
    sp_out(0x3F9, 0x00); sp_out(0x3FB, 0x80); sp_out(0x3F8, 0x03); sp_out(0x3F9, 0x00);   // 38400 baud
    sp_out(0x3FB, 0x03); sp_out(0x3FA, 0xC7); sp_out(0x3FC, 0x0B);
}
static void serial_putc(char c)
{
    for (int i = 0; i < 100000 && !(sp_in(0x3FD) & 0x20); i++) ;                           // wait for the transmitter
    sp_out(0x3F8, (uint8_t)c);
}

void _putchar(char character)                      // kernel messages: to the screen and to the serial port
{
    if (character == '\n') { printc('\r'); serial_putc('\r'); }
    printc(character);
    serial_putc(character);
}

static void draw_cell(int c, int r, int invert)
{
    if (gfx) return;
    struct cell *k = cell_at(c, r);
    uint8_t fg = k->fg, bg = k->bg;
    if ((k->flags & CF_BOLD) && fg < 8) fg += 8;                      // bold = bright
    int rev = ((k->flags & CF_REV) != 0) ^ invert;
    psf2_draw_char(&font, c * cw, r * ch, k->ch ? k->ch : ' ', palette[rev ? bg : fg], palette[rev ? fg : bg]);
}

static void cursor_hide(void) { if (cursor_drawn) { draw_cell(cx, cy, 0); cursor_drawn = 0; } }
static void cursor_show(void) { if (cursor_on && font_ready && !cursor_drawn) { draw_cell(cx, cy, 1); cursor_drawn = 1; } }

void term_batch_begin(void) { if (!batch++) cursor_hide(); }
void term_batch_end(void)   { if (batch > 0 && --batch == 0) cursor_show(); }

static void blank_range(int r, int c0, int c1)       // erase cells [c0, c1) of row r, with the current background
{
    if (gfx) return;
    c0 = clampi(c0, 0, cols);
    c1 = clampi(c1, 0, cols);
    if (c0 >= c1) return;
    for (int c = c0; c < c1; c++) { struct cell *k = cell_at(c, r); k->ch = ' '; k->fg = cur_fg; k->bg = cur_bg; k->flags = 0; }
    fb_fill(c0 * cw, r * ch, (c1 - c0) * cw, ch, palette[cur_bg]);
}

static void copy_row(int dst, int src)
{
    for (int c = 0; c < cols; c++) *cell_at(c, dst) = *cell_at(c, src);
}

static void scroll_up(int n)                         // lines move up inside the scroll region; blank lines appear at its bottom
{
    int h = bot - top + 1;
    if (n > h) n = h;
    if (n <= 0) return;
    for (int r = top; r + n <= bot; r++) copy_row(r, r + n);
    if (h > n && !gfx) fb_move_rows(top * ch, (top + n) * ch, (h - n) * ch);
    for (int r = bot - n + 1; r <= bot; r++) blank_range(r, 0, cols);
}

static void scroll_down(int n)
{
    int h = bot - top + 1;
    if (n > h) n = h;
    if (n <= 0) return;
    for (int r = bot; r - n >= top; r--) copy_row(r, r - n);
    if (h > n && !gfx) fb_move_rows((top + n) * ch, top * ch, (h - n) * ch);
    for (int r = top; r < top + n; r++) blank_range(r, 0, cols);
}

static void linefeed(void)      { if (cy == bot) scroll_up(1);   else if (cy < rows - 1) cy++; }
static void reverse_index(void) { if (cy == top) scroll_down(1); else if (cy > 0) cy--; }

static void put_glyph(uint8_t c)
{
    if (wrap_pending) { cx = 0; linefeed(); wrap_pending = 0; }
    struct cell *k = cell_at(cx, cy);
    k->ch = c; k->fg = cur_fg; k->bg = cur_bg; k->flags = cur_flags;
    draw_cell(cx, cy, 0);
    if (cx == cols - 1) wrap_pending = 1; else cx++;                  // deferred wrap, like xterm: writing column 80 doesn't scroll yet
}

static void reply(const char *s) { tty_input_seq(s); }                // only delivered when the program is in raw mode, which is when it asks

static void reply_pos(void)
{
    char b[24];
    int n = 0, v;
    b[n++] = 27; b[n++] = '[';
    v = cy + 1; if (v >= 100) b[n++] = '0' + v / 100; if (v >= 10) b[n++] = '0' + (v / 10) % 10; b[n++] = '0' + v % 10;
    b[n++] = ';';
    v = cx + 1; if (v >= 100) b[n++] = '0' + v / 100; if (v >= 10) b[n++] = '0' + (v / 10) % 10; b[n++] = '0' + v % 10;
    b[n++] = 'R'; b[n] = 0;
    reply(b);
}

static int arg(int i, int def) { return (i < nparams && params[i] > 0) ? params[i] : def; }   // 0 or missing = the default

static uint8_t map256(int n)
{
    if (n < 16) return (uint8_t)n;
    if (n >= 232) return n < 240 ? 0 : n < 248 ? 8 : 7;
    n -= 16;
    int r = n / 36, g = (n / 6) % 6, b = n % 6;
    uint8_t idx = (uint8_t)((r >= 3) | ((g >= 3) << 1) | ((b >= 3) << 2));
    return (uint8_t)(idx ? (r > 3 || g > 3 || b > 3 ? idx + 8 : idx) : (r + g + b ? 8 : 0));
}

static uint8_t map_rgb(int r, int g, int b)
{
    uint8_t idx = (uint8_t)((r > 127) | ((g > 127) << 1) | ((b > 127) << 2));
    return (uint8_t)((idx && (r > 200 || g > 200 || b > 200)) ? idx + 8 : idx);
}

static void sgr(void)
{
    int n = nparams ? nparams : 1;
    for (int i = 0; i < n; i++) {
        int v = i < nparams ? params[i] : 0;
        if (v == 0)               { cur_fg = 7; cur_bg = 0; cur_flags = 0; }
        else if (v == 1)          cur_flags |= CF_BOLD;
        else if (v == 22)         cur_flags &= (uint8_t)~CF_BOLD;
        else if (v == 7)          cur_flags |= CF_REV;
        else if (v == 27)         cur_flags &= (uint8_t)~CF_REV;
        else if (v >= 30 && v <= 37)   cur_fg = (uint8_t)(v - 30);
        else if (v >= 40 && v <= 47)   cur_bg = (uint8_t)(v - 40);
        else if (v >= 90 && v <= 97)   cur_fg = (uint8_t)(v - 90 + 8);
        else if (v >= 100 && v <= 107) cur_bg = (uint8_t)(v - 100 + 8);
        else if (v == 39)         cur_fg = 7;
        else if (v == 49)         cur_bg = 0;
        else if (v == 38 || v == 48) {                                // extended colors: consume their parameters
            uint8_t col = 7;
            if (i + 2 < nparams && params[i + 1] == 5)       { col = map256(params[i + 2]); i += 2; }
            else if (i + 4 < nparams && params[i + 1] == 2)  { col = map_rgb(params[i + 2], params[i + 3], params[i + 4]); i += 4; }
            else break;
            if (v == 38) cur_fg = col; else cur_bg = col;
        }
        /* underline, blink, ACS charset switches (10, 11, ...): accepted and ignored */
    }
}

static void csi(uint8_t f)
{
    int n, lim, saved_top;
    switch (f) {
    case 'A': n = arg(0, 1); lim = (cy >= top && cy <= bot) ? top : 0;        cy -= n; if (cy < lim) cy = lim; wrap_pending = 0; break;
    case 'B': case 'e': n = arg(0, 1); lim = (cy >= top && cy <= bot) ? bot : rows - 1; cy += n; if (cy > lim) cy = lim; wrap_pending = 0; break;
    case 'C': case 'a': cx = clampi(cx + arg(0, 1), 0, cols - 1); wrap_pending = 0; break;
    case 'D': cx = clampi(cx - arg(0, 1), 0, cols - 1); wrap_pending = 0; break;
    case 'E': cy = clampi(cy + arg(0, 1), 0, rows - 1); cx = 0; wrap_pending = 0; break;
    case 'F': cy = clampi(cy - arg(0, 1), 0, rows - 1); cx = 0; wrap_pending = 0; break;
    case 'G': case '`': cx = clampi(arg(0, 1) - 1, 0, cols - 1); wrap_pending = 0; break;
    case 'd': cy = clampi(arg(0, 1) - 1, 0, rows - 1); wrap_pending = 0; break;
    case 'H': case 'f': cy = clampi(arg(0, 1) - 1, 0, rows - 1); cx = clampi(arg(1, 1) - 1, 0, cols - 1); wrap_pending = 0; break;

    case 'J': n = nparams ? params[0] : 0;
        if (n == 0)      { blank_range(cy, cx, cols); for (int r = cy + 1; r < rows; r++) blank_range(r, 0, cols); }
        else if (n == 1) { for (int r = 0; r < cy; r++) blank_range(r, 0, cols); blank_range(cy, 0, cx + 1); }
        else             { for (int r = 0; r < rows; r++) blank_range(r, 0, cols); }
        break;
    case 'K': n = nparams ? params[0] : 0;
        if (n == 0) blank_range(cy, cx, cols); else if (n == 1) blank_range(cy, 0, cx + 1); else blank_range(cy, 0, cols);
        break;
    case 'L': if (cy >= top && cy <= bot) { saved_top = top; top = cy; scroll_down(arg(0, 1)); top = saved_top; cx = 0; } break;
    case 'M': if (cy >= top && cy <= bot) { saved_top = top; top = cy; scroll_up(arg(0, 1));   top = saved_top; cx = 0; } break;
    case '@': n = clampi(arg(0, 1), 1, cols - cx);                           // insert blank characters
        for (int c = cols - 1; c >= cx + n; c--) *cell_at(c, cy) = *cell_at(c - n, cy);
        blank_range(cy, cx, cx + n);
        for (int c = cx + n; c < cols; c++) draw_cell(c, cy, 0);
        break;
    case 'P': n = clampi(arg(0, 1), 1, cols - cx);                           // delete characters
        for (int c = cx; c + n < cols; c++) *cell_at(c, cy) = *cell_at(c + n, cy);
        blank_range(cy, cols - n, cols);
        for (int c = cx; c < cols - n; c++) draw_cell(c, cy, 0);
        break;
    case 'X': blank_range(cy, cx, cx + arg(0, 1)); break;
    case 'S': scroll_up(arg(0, 1)); break;
    case 'T': scroll_down(arg(0, 1)); break;
    case 'm': sgr(); break;
    case 'r': {                                                               // set the scroll region
        int t = arg(0, 1) - 1, b = arg(1, rows) - 1;
        if (t < b && b < rows) { top = t; bot = b; } else { top = 0; bot = rows - 1; }
        cx = 0; cy = 0; wrap_pending = 0;
        break;
    }
    case 's': saved_x = cx; saved_y = cy; saved_fg = cur_fg; saved_bg = cur_bg; saved_flags = cur_flags; break;
    case 'u': cx = saved_x; cy = saved_y; cur_fg = saved_fg; cur_bg = saved_bg; cur_flags = saved_flags; wrap_pending = 0; break;
    case 'n': n = nparams ? params[0] : 0; if (n == 5) reply("\033[0n"); else if (n == 6) reply_pos(); break;
    case 'c': if (!priv) reply("\033[?6c"); break;                            // "I am a VT102"
    case 'h': case 'l': if (priv == '?' && nparams && params[0] == 25) cursor_on = (f == 'h'); break;
    default: break;                                                           // everything else is ignored, never fatal
    }
}

static void control(uint8_t c)                       // C0 characters
{
    switch (c) {
    case 0x08: if (cx > 0) cx--; wrap_pending = 0; break;                     // backspace: moves, does not erase
    case 0x09: cx = clampi((cx + 8) & ~7, 0, cols - 1); wrap_pending = 0; break;
    case 0x0A: case 0x0B: case 0x0C: linefeed(); break;                       // line feed: down only (the tty layer adds the CR)
    case 0x0D: cx = 0; wrap_pending = 0; break;
    default: break;                                                           // bell, shift in/out, ...
    }
}

static void reset_terminal(void)
{
    cur_fg = 7; cur_bg = 0; cur_flags = 0;
    top = 0; bot = rows - 1;
    cx = cy = 0; wrap_pending = 0;
    for (int r = 0; r < rows; r++) blank_range(r, 0, cols);
}

static void feed(uint8_t c)
{
    if (utf8_left) { if ((c & 0xC0) == 0x80) { utf8_left--; return; } utf8_left = 0; }

    switch (st) {
    case S_NORM:
        if (c == 0x1B) st = S_ESC;
        else if (c < 0x20) control(c);
        else if (c == 0x7F) { }
        else if (c >= 0xC0) { utf8_left = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : 1; put_glyph('?'); }
        else if (c >= 0x80) { }                                               // stray continuation byte
        else put_glyph(c);
        break;

    case S_ESC:
        st = S_NORM;
        switch (c) {
        case '[': st = S_CSI; nparams = 0; priv = 0; for (int i = 0; i < 8; i++) params[i] = 0; break;
        case ']': st = S_OSC; break;
        case '(': case ')': case '*': case '+': case '#': st = S_SKIP1; break;   // charset selection: swallow the next byte
        case '7': saved_x = cx; saved_y = cy; saved_fg = cur_fg; saved_bg = cur_bg; saved_flags = cur_flags; break;
        case '8': cx = saved_x; cy = saved_y; cur_fg = saved_fg; cur_bg = saved_bg; cur_flags = saved_flags; wrap_pending = 0; break;
        case 'M': reverse_index(); break;
        case 'D': linefeed(); break;
        case 'E': cx = 0; linefeed(); break;
        case 'c': reset_terminal(); break;
        default: break;                                                       // ESC = and ESC > (keypad modes), and the rest
        }
        break;

    case S_SKIP1: st = S_NORM; break;

    case S_OSC:                                                               // window titles etc.: swallowed until BEL or ST
        if (c == 0x07) st = S_NORM;
        else if (c == 0x1B) st = S_ESC;
        break;

    case S_CSI:
        if (c >= '0' && c <= '9') {
            if (nparams == 0) nparams = 1;
            int *p = &params[nparams - 1];
            if (*p < 9999) *p = *p * 10 + (c - '0');
        } else if (c == ';') {
            if (nparams == 0) nparams = 1;
            if (nparams < 8) nparams++;
        } else if (c == '?' || c == '>' || c == '=' || c == '<') {
            priv = c;
        } else if (c >= 0x20 && c <= 0x2F) {
            /* intermediate bytes: ignored */
        } else if (c >= 0x40 && c <= 0x7E) {
            csi(c);
            st = S_NORM;
        } else if (c == 0x1B) {
            st = S_ESC;
        } else if (c == 0x18 || c == 0x1A) {
            st = S_NORM;
        } else if (c < 0x20) {
            control(c);
        }
        break;
    }
}

static void term_redraw(void)
{
    fb_clear(palette[0]);
    for (int r = 0; r < rows; r++)
        for (int c = 0; c < cols; c++) draw_cell(c, r, 0);
    cursor_drawn = 0;
    cursor_show();
}

void term_set_graphics(int on)
{
    if (!font_ready) return;
    if (on) { cursor_hide(); gfx = 1; }
    else if (gfx) { gfx = 0; term_redraw(); }            // back to text: the whole screen is redrawn from the cell grid
}

/* ---------- public interface ---------- */

int term_init(const uint8_t *font_data, uint32_t font_size)
{
    if (psf2_load(&font, font_data, font_size) < 0) return -1;

    cw = (int)font.header->width;
    ch = (int)font.header->height;
    cols = clampi((int)(fb_width / cw), 1, MAX_COLS);
    rows = clampi((int)(fb_height / ch), 1, MAX_ROWS);
    font_ready = 1;

    fb_clear(palette[0]);
    for (int i = 0; i < MAX_ROWS * MAX_COLS; i++) { cells[i].ch = ' '; cells[i].fg = 7; cells[i].bg = 0; cells[i].flags = 0; }
    reset_terminal();
    cursor_show();
    return 0;
}

void term_get_size(uint32_t *r, uint32_t *c, uint32_t *xpix, uint32_t *ypix)
{
    *r = rows; *c = cols; *xpix = fb_width; *ypix = fb_height;
}

void setcur(uint8_t X, uint8_t Y)
{
    term_batch_begin();
    cx = clampi(X, 0, cols - 1);
    cy = clampi(Y, 0, rows - 1);
    wrap_pending = 0;
    term_batch_end();
}

void printc(char c)
{
    if (!font_ready) return;
    term_batch_begin();
    feed((uint8_t)c);
    term_batch_end();
}

void print(const char *text, ...)
{
    va_list args;
    va_start(args, text);
    vprintf_(text, args);
    va_end(args);
}