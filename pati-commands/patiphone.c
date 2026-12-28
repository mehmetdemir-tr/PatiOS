#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <pty.h>
#include <utmp.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <dirent.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <linux/vt.h>
#include <linux/kd.h>

#define OLCEK 2
#define GLYPH_W (8 * OLCEK)
#define GLYPH_H (8 * OLCEK)
#define CELL_W (9 * OLCEK)
#define CELL_H (10 * OLCEK)
#define KENAR_X 18
#define KENAR_Y 64
#define UST_BAR_H 44
#define MAX_COLS 128
#define MAX_ROWS 140

#define DEFAULT_FG 0xFFF5F5F5u
#define DEFAULT_BG 0xFF0B131Eu
#define TOP_BAR_BG 0xFF132238u
#define TOP_BAR_LINE 0xFF00E676u

#define ATTR_BOLD 1
#define ATTR_DIM 2
#define ATTR_UNDERLINE 4
#define ATTR_REVERSE 8

static int fb_fd = -1;
static uint32_t *fb_ptr = NULL;
static struct fb_var_screeninfo vinfo;
static uint32_t fb_w = 1080;
static uint32_t fb_h = 2400;
static uint32_t fb_stride = 1080;
static int fb_bpp = 32;

static int g_cols = 58;
static int g_rows = 114;

static int g_master_fd = -1;

static pid_t g_launcher_pid = -1;
static int g_mt_slots[16];
static int g_mt_cur_slot = 0;
static int g_gesture_latched = 0;
static volatile int screen_dirty = 1;

static void spawn_launcher(void) {
    if (g_launcher_pid > 0) return;
    pid_t pid = fork();
    if (pid < 0) return;
    if (pid == 0) {
        setsid();
        int lfd = open("/tmp/launcher.log", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (lfd >= 0) {
            dup2(lfd, STDIN_FILENO);
            dup2(lfd, STDOUT_FILENO);
            dup2(lfd, STDERR_FILENO);
            if (lfd > 2) close(lfd);
        } else {
            int nfd = open("/dev/null", O_RDWR);
            if (nfd >= 0) {
                dup2(nfd, STDIN_FILENO);
                dup2(nfd, STDOUT_FILENO);
                dup2(nfd, STDERR_FILENO);
                if (nfd > 2) close(nfd);
            }
        }
        char *argv[] = { "/bin/launcher", NULL };
        execv("/bin/launcher", argv);
        _exit(127);
    }
    g_launcher_pid = pid;
    screen_dirty = 1;
}

static void touch_input_event(const struct input_event *ev) {
    if (ev->type == EV_ABS) {
        if (ev->code == ABS_MT_SLOT) {
            int s = ev->value;
            if (s < 0) s = 0;
            if (s > 15) s = 15;
            g_mt_cur_slot = s;
        } else if (ev->code == ABS_MT_TRACKING_ID) {
            g_mt_slots[g_mt_cur_slot] = (ev->value >= 0) ? 1 : 0;
        }
    } else if (ev->type == EV_SYN && ev->code == SYN_REPORT) {
        int cnt = 0;
        for (int k = 0; k < 16; k++) cnt += g_mt_slots[k];
        if (cnt < 3) g_gesture_latched = 0;
        if (cnt >= 3 && !g_gesture_latched && g_launcher_pid <= 0) {
            g_gesture_latched = 1;
            spawn_launcher();
        }
    }
}

typedef struct {
    uint32_t ch;
    uint32_t fg;
    uint32_t bg;
    uint8_t attr;
} Cell;

static Cell screen_buf[MAX_ROWS * MAX_COLS];

static int cur_row = 0;
static int cur_col = 0;
static int saved_row = 0;
static int saved_col = 0;
static int scroll_top = 0;
static int scroll_bottom = 0;
static int wrap_pending = 0;
static int cursor_visible = 1;

static uint32_t cur_fg = DEFAULT_FG;
static uint32_t cur_bg = DEFAULT_BG;
static uint8_t cur_attr = 0;

static int parse_state = 0; /* 0 ground, 1 ESC, 2 CSI, 3 OSC, 4 OSC_ESC, 5 DCS, 6 DCS_ESC, 7 charset */
static int csi_private = 0;
static int csi_inter = 0;
static int csi_params[16];
static int csi_nparams = 0;
static int csi_cur = 0;
static int csi_have = 0;

static char osc_buf[256];
static int osc_len = 0;

static uint32_t u8_cp = 0;
static int u8_need = 0;

static const uint32_t palette[16] = {
    0xFF1A1A1Au, 0xFFFF5252u, 0xFF00E676u, 0xFFFFD54Fu,
    0xFF42A5F5u, 0xFFAB47BCu, 0xFF26C6DAu, 0xFFECEFF1u,
    0xFF78909Cu, 0xFFFF8A80u, 0xFF69F0AEu, 0xFFFFE082u,
    0xFF90CAF9u, 0xFFCE93D8u, 0xFF80DEEAu, 0xFFFFFFFFu
};

static const uint8_t font8x8[96][8] = {
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x18,0x3C,0x3C,0x18,0x18,0x00,0x18,0x00},
    {0x36,0x36,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x36,0x36,0x7F,0x36,0x7F,0x36,0x36,0x00},
    {0x0C,0x3E,0x03,0x1E,0x30,0x1F,0x0C,0x00},
    {0x00,0x63,0x33,0x18,0x0C,0x66,0x63,0x00},
    {0x1C,0x36,0x1C,0x6E,0x3B,0x33,0x6E,0x00},
    {0x06,0x06,0x03,0x00,0x00,0x00,0x00,0x00},
    {0x18,0x0C,0x06,0x06,0x06,0x0C,0x18,0x00},
    {0x06,0x0C,0x18,0x18,0x18,0x0C,0x06,0x00},
    {0x00,0x66,0x3C,0xFF,0x3C,0x66,0x00,0x00},
    {0x00,0x0C,0x0C,0x3F,0x0C,0x0C,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C,0x06},
    {0x00,0x00,0x00,0x3F,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C,0x00},
    {0x60,0x30,0x18,0x0C,0x06,0x03,0x01,0x00},
    {0x3E,0x63,0x73,0x7B,0x6F,0x67,0x3E,0x00},
    {0x0C,0x0E,0x0C,0x0C,0x0C,0x0C,0x3F,0x00},
    {0x1E,0x33,0x30,0x1C,0x06,0x33,0x3F,0x00},
    {0x1E,0x33,0x30,0x1C,0x30,0x33,0x1E,0x00},
    {0x38,0x3C,0x36,0x33,0x7F,0x30,0x78,0x00},
    {0x3F,0x03,0x1F,0x30,0x30,0x33,0x1E,0x00},
    {0x1C,0x06,0x03,0x1F,0x33,0x33,0x1E,0x00},
    {0x3F,0x33,0x30,0x18,0x0C,0x0C,0x0C,0x00},
    {0x1E,0x33,0x33,0x1E,0x33,0x33,0x1E,0x00},
    {0x1E,0x33,0x33,0x3E,0x30,0x18,0x0E,0x00},
    {0x00,0x0C,0x0C,0x00,0x00,0x0C,0x0C,0x00},
    {0x00,0x0C,0x0C,0x00,0x00,0x0C,0x0C,0x06},
    {0x18,0x0C,0x06,0x03,0x06,0x0C,0x18,0x00},
    {0x00,0x00,0x3F,0x00,0x00,0x3F,0x00,0x00},
    {0x06,0x0C,0x18,0x30,0x18,0x0C,0x06,0x00},
    {0x1E,0x33,0x30,0x18,0x0C,0x00,0x0C,0x00},
    {0x3E,0x63,0x7B,0x7B,0x7B,0x03,0x1E,0x00},
    {0x0C,0x1E,0x33,0x33,0x3F,0x33,0x33,0x00},
    {0x3F,0x66,0x66,0x3E,0x66,0x66,0x3F,0x00},
    {0x3C,0x66,0x03,0x03,0x03,0x66,0x3C,0x00},
    {0x1F,0x36,0x66,0x66,0x66,0x36,0x1F,0x00},
    {0x7F,0x46,0x16,0x1E,0x16,0x46,0x7F,0x00},
    {0x7F,0x46,0x16,0x1E,0x16,0x06,0x0F,0x00},
    {0x3C,0x66,0x03,0x03,0x73,0x66,0x7C,0x00},
    {0x33,0x33,0x33,0x3F,0x33,0x33,0x33,0x00},
    {0x1E,0x0C,0x0C,0x0C,0x0C,0x0C,0x1E,0x00},
    {0x78,0x30,0x30,0x30,0x33,0x33,0x1E,0x00},
    {0x67,0x66,0x36,0x1E,0x36,0x66,0x67,0x00},
    {0x0F,0x06,0x06,0x06,0x46,0x66,0x7F,0x00},
    {0x63,0x77,0x7F,0x7F,0x6B,0x63,0x63,0x00},
    {0x63,0x67,0x6F,0x7B,0x73,0x63,0x63,0x00},
    {0x1C,0x36,0x63,0x63,0x63,0x36,0x1C,0x00},
    {0x3F,0x66,0x66,0x3E,0x06,0x06,0x0F,0x00},
    {0x1E,0x33,0x33,0x33,0x3B,0x1E,0x38,0x00},
    {0x3F,0x66,0x66,0x3E,0x36,0x66,0x67,0x00},
    {0x1E,0x33,0x07,0x0E,0x38,0x33,0x1E,0x00},
    {0x3F,0x2D,0x0C,0x0C,0x0C,0x0C,0x1E,0x00},
    {0x33,0x33,0x33,0x33,0x33,0x33,0x3F,0x00},
    {0x33,0x33,0x33,0x33,0x33,0x1E,0x0C,0x00},
    {0x63,0x63,0x63,0x6B,0x7F,0x77,0x63,0x00},
    {0x63,0x63,0x36,0x1C,0x1C,0x36,0x63,0x00},
    {0x33,0x33,0x33,0x1E,0x0C,0x0C,0x1E,0x00},
    {0x7F,0x63,0x31,0x18,0x4C,0x66,0x7F,0x00},
    {0x1E,0x06,0x06,0x06,0x06,0x06,0x1E,0x00},
    {0x03,0x06,0x0C,0x18,0x30,0x60,0x40,0x00},
    {0x1E,0x18,0x18,0x18,0x18,0x18,0x1E,0x00},
    {0x08,0x1C,0x36,0x63,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xFF},
    {0x0C,0x0C,0x18,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x1E,0x30,0x3E,0x33,0x6E,0x00},
    {0x07,0x06,0x06,0x3E,0x66,0x66,0x3B,0x00},
    {0x00,0x00,0x1E,0x33,0x03,0x33,0x1E,0x00},
    {0x38,0x30,0x30,0x3e,0x33,0x33,0x6E,0x00},
    {0x00,0x00,0x1E,0x33,0x3f,0x03,0x1E,0x00},
    {0x1C,0x36,0x06,0x0f,0x06,0x06,0x0F,0x00},
    {0x00,0x00,0x6E,0x33,0x33,0x3E,0x30,0x1F},
    {0x07,0x06,0x36,0x6E,0x66,0x66,0x67,0x00},
    {0x0C,0x00,0x0E,0x0C,0x0C,0x0C,0x1E,0x00},
    {0x30,0x00,0x30,0x30,0x30,0x33,0x33,0x1E},
    {0x07,0x06,0x66,0x36,0x1E,0x36,0x67,0x00},
    {0x0E,0x0C,0x0C,0x0C,0x0C,0x0C,0x1E,0x00},
    {0x00,0x00,0x33,0x7F,0x7F,0x6B,0x63,0x00},
    {0x00,0x00,0x1F,0x33,0x33,0x33,0x33,0x00},
    {0x00,0x00,0x1E,0x33,0x33,0x33,0x1E,0x00},
    {0x00,0x00,0x3B,0x66,0x66,0x3E,0x06,0x0F},
    {0x00,0x00,0x6E,0x33,0x33,0x3E,0x30,0x78},
    {0x00,0x00,0x3B,0x6E,0x66,0x06,0x0F,0x00},
    {0x00,0x00,0x3E,0x03,0x1E,0x30,0x1F,0x00},
    {0x08,0x0C,0x3E,0x0C,0x0C,0x2C,0x18,0x00},
    {0x00,0x00,0x33,0x33,0x33,0x33,0x6E,0x00},
    {0x00,0x00,0x33,0x33,0x33,0x1E,0x0C,0x00},
    {0x00,0x00,0x63,0x6B,0x7F,0x7F,0x36,0x00},
    {0x00,0x00,0x63,0x36,0x1C,0x36,0x63,0x00},
    {0x00,0x00,0x33,0x33,0x33,0x3E,0x30,0x1F},
    {0x00,0x00,0x3F,0x19,0x0C,0x26,0x3F,0x00},
    {0x38,0x0C,0x0C,0x07,0x0C,0x0C,0x38,0x00},
    {0x18,0x18,0x18,0x00,0x18,0x18,0x18,0x00},
    {0x07,0x0C,0x0C,0x38,0x0C,0x0C,0x07,0x00},
    {0x6E,0x3B,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}
};

static uint32_t comp_to_bits(uint32_t v, int len) {
    if (len <= 0) return 0;
    if (len == 8) return v;
    if (len < 8) return v >> (8 - len);
    return v << (len - 8);
}

static uint32_t fb_color(uint32_t argb) {
    uint32_t r = (argb >> 16) & 0xFF;
    uint32_t g = (argb >> 8) & 0xFF;
    uint32_t b = argb & 0xFF;
    uint32_t a = (argb >> 24) & 0xFF;
    uint32_t out = 0;
    if (vinfo.red.length)   out |= comp_to_bits(r, vinfo.red.length)   << vinfo.red.offset;
    if (vinfo.green.length) out |= comp_to_bits(g, vinfo.green.length) << vinfo.green.offset;
    if (vinfo.blue.length)  out |= comp_to_bits(b, vinfo.blue.length)  << vinfo.blue.offset;
    if (vinfo.transp.length) out |= comp_to_bits(a, vinfo.transp.length) << vinfo.transp.offset;
    return out;
}

static void ekran_yenile(void) {
    if (fb_fd >= 0 && fb_ptr) {
        vinfo.activate |= FB_ACTIVATE_NOW | FB_ACTIVATE_FORCE;
        ioctl(fb_fd, FBIOPAN_DISPLAY, &vinfo);
    }
}

static void ust_bar_ciz(void) {
    if (!fb_ptr) return;
    uint32_t bg = fb_color(TOP_BAR_BG);
    uint32_t ln = fb_color(TOP_BAR_LINE);
    for (uint32_t y = 0; y < UST_BAR_H && y < fb_h; y++) {
        uint32_t *row = fb_ptr + (size_t)y * fb_stride;
        for (uint32_t x = 0; x < fb_w; x++) row[x] = bg;
    }
    if (UST_BAR_H < fb_h) {
        uint32_t *row = fb_ptr + (size_t)UST_BAR_H * fb_stride;
        for (uint32_t x = 0; x < fb_w; x++) row[x] = ln;
    }
}


static Cell *cell_at(int r, int c) {
    return &screen_buf[r * MAX_COLS + c];
}

static void cell_blank(int r, int c) {
    Cell *p = cell_at(r, c);
    p->ch = ' ';
    p->fg = cur_fg;
    p->bg = cur_bg;
    p->attr = 0;
}

static void clear_region_rows(int top, int bottom) {
    for (int r = top; r <= bottom && r < g_rows; r++)
        for (int c = 0; c < g_cols; c++) cell_blank(r, c);
}

static void scroll_up(int top, int bottom, int n) {
    if (top < 0) top = 0;
    if (bottom >= g_rows) bottom = g_rows - 1;
    if (n <= 0 || top > bottom) return;
    int h = bottom - top + 1;
    if (n > h) n = h;
    for (int r = top; r <= bottom - n; r++)
        memmove(cell_at(r, 0), cell_at(r + n, 0), (size_t)g_cols * sizeof(Cell));
    for (int r = bottom - n + 1; r <= bottom; r++)
        for (int c = 0; c < g_cols; c++) cell_blank(r, c);
    screen_dirty = 1;
}

static void scroll_down(int top, int bottom, int n) {
    if (top < 0) top = 0;
    if (bottom >= g_rows) bottom = g_rows - 1;
    if (n <= 0 || top > bottom) return;
    int h = bottom - top + 1;
    if (n > h) n = h;
    for (int r = bottom; r >= top + n; r--)
        memmove(cell_at(r, 0), cell_at(r - n, 0), (size_t)g_cols * sizeof(Cell));
    for (int r = top; r < top + n; r++)
        for (int c = 0; c < g_cols; c++) cell_blank(r, c);
    screen_dirty = 1;
}

static void ekran_temizle(void) {
    for (int r = 0; r < g_rows; r++)
        for (int c = 0; c < g_cols; c++) {
            Cell *p = cell_at(r, c);
            p->ch = ' ';
            p->fg = cur_fg;
            p->bg = cur_bg;
            p->attr = 0;
        }
    cur_row = 0;
    cur_col = 0;
    wrap_pending = 0;
    scroll_top = 0;
    scroll_bottom = g_rows - 1;
    screen_dirty = 1;
}

static void write_str(const char *path, const char *val) {
    int fd = open(path, O_WRONLY | O_TRUNC);
    if (fd < 0) return;
    write(fd, val, strlen(val));
    close(fd);
}

static void usb_acm_console(void) {
    pid_t pid = fork();
    if (pid != 0) return;
    setsid();

    mkdir("/sys/kernel/config", 0755);
    mount("none", "/sys/kernel/config", "configfs", 0, NULL);

    const char *g = "/sys/kernel/config/usb_gadget/pati";
    mkdir(g, 0755);
    write_str("/sys/kernel/config/usb_gadget/pati/idVendor", "0x18d1");
    write_str("/sys/kernel/config/usb_gadget/pati/idProduct", "0x4ee7");
    mkdir("/sys/kernel/config/usb_gadget/pati/strings/0x409", 0755);
    write_str("/sys/kernel/config/usb_gadget/pati/strings/0x409/serialnumber", "patios");
    write_str("/sys/kernel/config/usb_gadget/pati/strings/0x409/manufacturer", "PatiOS");
    write_str("/sys/kernel/config/usb_gadget/pati/strings/0x409/product", "PatiOS Console");
    mkdir("/sys/kernel/config/usb_gadget/pati/configs/c.1", 0755);
    mkdir("/sys/kernel/config/usb_gadget/pati/configs/c.1/strings/0x409", 0755);
    write_str("/sys/kernel/config/usb_gadget/pati/configs/c.1/strings/0x409/configuration", "acm");
    mkdir("/sys/kernel/config/usb_gadget/pati/functions/acm.usb0", 0755);
    unlink("/sys/kernel/config/usb_gadget/pati/configs/c.1/acm.usb0");
    symlink("/sys/kernel/config/usb_gadget/pati/functions/acm.usb0",
            "/sys/kernel/config/usb_gadget/pati/configs/c.1/acm.usb0");

    DIR *d = opendir("/sys/class/udc");
    if (d) {
        struct dirent *de;
        while ((de = readdir(d))) {
            if (de->d_name[0] == '.') continue;
            write_str("/sys/kernel/config/usb_gadget/pati/UDC", de->d_name);
            break;
        }
        closedir(d);
    }

    for (int i = 0; i < 50; i++) {
        int fd = open("/dev/ttyGS0", O_RDWR | O_NOCTTY);
        if (fd >= 0) { close(fd); break; }
        usleep(200000);
    }

    for (;;) {
        int fd = open("/dev/ttyGS0", O_RDWR | O_NOCTTY);
        if (fd < 0) { sleep(1); continue; }
        pid_t sh = fork();
        if (sh == 0) {
            setsid();
            ioctl(fd, TIOCSCTTY, 0);
            dup2(fd, 0); dup2(fd, 1); dup2(fd, 2);
            if (fd > 2) close(fd);
            char *argv[] = { "/bin/shell", NULL };
            execv("/bin/shell", argv);
            argv[0] = "/bin/sh";
            execv("/bin/sh", argv);
            _exit(127);
        }
        close(fd);
        int st;
        if (sh > 0) waitpid(sh, &st, 0);
        sleep(1);
    }
    _exit(0);
}

static void reply_str(const char *s) {
    if (g_master_fd < 0) return;
    size_t len = strlen(s);
    ssize_t off = 0;
    while (off < (ssize_t)len) {
        ssize_t w = write(g_master_fd, s + off, len - (size_t)off);
        if (w < 0) {
            if (errno == EINTR) continue;
            break;
        }
        off += w;
    }
}

static void reply_fmt(const char *fmt, ...) {
    char b[128];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    reply_str(b);
}


static uint32_t map_unicode(uint32_t cp) {
    if (cp >= 0x300 && cp <= 0x36F) return 0;
    if (cp < 128) return cp;
    switch (cp) {
        case 0x00E7: return 'c'; case 0x00C7: return 'C';
        case 0x011F: return 'g'; case 0x011E: return 'G';
        case 0x0131: return 'i'; case 0x0130: return 'I';
        case 0x00F6: return 'o'; case 0x00D6: return 'O';
        case 0x015F: return 's'; case 0x015E: return 'S';
        case 0x00FC: return 'u'; case 0x00DC: return 'U';
        case 0x00E2: return 'a'; case 0x00C2: return 'A';
        case 0x00EE: return 'i'; case 0x00CE: return 'I';
        case 0x00FB: return 'u'; case 0x00DB: return 'U';
        case 0x2018: case 0x2019: return '\'';
        case 0x201C: case 0x201D: return '"';
        case 0x2013: case 0x2014: case 0x2212: return '-';
        case 0x2026: return '.';
        case 0x2022: case 0x00B7: return '*';
        case 0x00A0: return ' ';
        case 0x2500: case 0x2501: case 0x2504: case 0x2505: return '-';
        case 0x2502: case 0x2503: return '|';
        case 0x250C: case 0x250F: case 0x2510: case 0x2513:
        case 0x2514: case 0x2517: case 0x2518: case 0x251B:
        case 0x251C: case 0x2523: case 0x2524: case 0x252B:
        case 0x252C: case 0x2533: case 0x2534: case 0x253B:
        case 0x253C: case 0x254B: return '+';
        default: return '?';
    }
}


static void newline_down(void) {
    wrap_pending = 0;
    if (cur_row == scroll_bottom) {
        scroll_up(scroll_top, scroll_bottom, 1);
    } else if (cur_row < g_rows - 1) {
        cur_row++;
    }
    screen_dirty = 1;
}

static void put_cell(uint32_t cp) {
    if (cp == 0) return;
    if (wrap_pending) {
        cur_col = 0;
        newline_down();
        wrap_pending = 0;
    }
    Cell *p = cell_at(cur_row, cur_col);
    p->ch = cp;
    p->fg = cur_fg;
    p->bg = cur_bg;
    p->attr = cur_attr;
    if (cur_col >= g_cols - 1) {
        cur_col = g_cols - 1;
        wrap_pending = 1;
    } else {
        cur_col++;
    }
    screen_dirty = 1;
}

static uint32_t color256(int idx) {
    if (idx < 0) idx = 0;
    if (idx < 16) return palette[idx];
    if (idx < 232) {
        int v = idx - 16;
        int r = v / 36, g = (v / 6) % 6, b = v % 6;
        static const int lv[6] = {0, 95, 135, 175, 215, 255};
        return 0xFF000000u | ((uint32_t)lv[r] << 16) | ((uint32_t)lv[g] << 8) | (uint32_t)lv[b];
    }
    if (idx < 256) {
        uint32_t g = (uint32_t)(8 + (idx - 232) * 10);
        return 0xFF000000u | (g << 16) | (g << 8) | g;
    }
    return DEFAULT_FG;
}

static int csi_p(int i, int def) {
    if (i >= csi_nparams) return def;
    int v = csi_params[i];
    return (v <= 0) ? def : v;
}

static void handle_sgr(void) {
    if (csi_nparams == 0) {
        cur_fg = DEFAULT_FG; cur_bg = DEFAULT_BG; cur_attr = 0;
        return;
    }
    for (int i = 0; i < csi_nparams; i++) {
        int v = csi_params[i];
        if (v == 0) { cur_fg = DEFAULT_FG; cur_bg = DEFAULT_BG; cur_attr = 0; }
        else if (v == 1) cur_attr |= ATTR_BOLD;
        else if (v == 2) cur_attr |= ATTR_DIM;
        else if (v == 4) cur_attr |= ATTR_UNDERLINE;
        else if (v == 7) cur_attr |= ATTR_REVERSE;
        else if (v == 22) cur_attr &= (uint8_t)~(ATTR_BOLD | ATTR_DIM);
        else if (v == 24) cur_attr &= (uint8_t)~ATTR_UNDERLINE;
        else if (v == 27) cur_attr &= (uint8_t)~ATTR_REVERSE;
        else if (v >= 30 && v <= 37) cur_fg = palette[v - 30];
        else if (v == 39) cur_fg = DEFAULT_FG;
        else if (v >= 40 && v <= 47) cur_bg = palette[v - 40];
        else if (v == 49) cur_bg = DEFAULT_BG;
        else if (v >= 90 && v <= 97) cur_fg = palette[8 + (v - 90)];
        else if (v >= 100 && v <= 107) cur_bg = palette[8 + (v - 100)];
        else if (v == 38 || v == 48) {
            uint32_t col = (v == 38) ? cur_fg : cur_bg;
            if (i + 1 < csi_nparams && csi_params[i + 1] == 5 && i + 2 < csi_nparams) {
                col = color256(csi_params[i + 2]);
                i += 2;
            } else if (i + 1 < csi_nparams && csi_params[i + 1] == 2 && i + 4 < csi_nparams) {
                col = 0xFF000000u | ((uint32_t)(csi_params[i + 2] & 0xFF) << 16)
                      | ((uint32_t)(csi_params[i + 3] & 0xFF) << 8)
                      | (uint32_t)(csi_params[i + 4] & 0xFF);
                i += 4;
            }
            if (v == 38) cur_fg = col; else cur_bg = col;
        }
    }
}

static void csi_execute(int final) {
    int n, row, col;
    switch (final) {
    case 'A': n = csi_p(0, 1); cur_row -= n; if (cur_row < scroll_top) cur_row = scroll_top; wrap_pending = 0; screen_dirty = 1; break;
    case 'B': n = csi_p(0, 1); cur_row += n; if (cur_row > scroll_bottom) cur_row = scroll_bottom; wrap_pending = 0; screen_dirty = 1; break;
    case 'C': n = csi_p(0, 1); cur_col += n; if (cur_col >= g_cols) cur_col = g_cols - 1; wrap_pending = 0; screen_dirty = 1; break;
    case 'D': n = csi_p(0, 1); cur_col -= n; if (cur_col < 0) cur_col = 0; wrap_pending = 0; screen_dirty = 1; break;
    case 'E': n = csi_p(0, 1); cur_row += n; if (cur_row > scroll_bottom) cur_row = scroll_bottom; cur_col = 0; wrap_pending = 0; screen_dirty = 1; break;
    case 'F': n = csi_p(0, 1); cur_row -= n; if (cur_row < scroll_top) cur_row = scroll_top; cur_col = 0; wrap_pending = 0; screen_dirty = 1; break;
    case 'G': case '`':
        col = csi_p(0, 1) - 1; if (col < 0) col = 0; if (col >= g_cols) col = g_cols - 1;
        cur_col = col; wrap_pending = 0; screen_dirty = 1; break;
    case 'd':
        row = csi_p(0, 1) - 1; if (row < 0) row = 0; if (row >= g_rows) row = g_rows - 1;
        cur_row = row; wrap_pending = 0; screen_dirty = 1; break;
    case 'e': n = csi_p(0, 1); cur_row += n; if (cur_row >= g_rows) cur_row = g_rows - 1; wrap_pending = 0; screen_dirty = 1; break;
    case 'H': case 'f':
        row = csi_p(0, 1) - 1; col = csi_p(1, 1) - 1;
        if (row < 0) row = 0;
        if (row >= g_rows) row = g_rows - 1;
        if (col < 0) col = 0;
        if (col >= g_cols) col = g_cols - 1;
        cur_row = row; cur_col = col; wrap_pending = 0; screen_dirty = 1; break;
    case 'J': {
        int mode = csi_p(0, 0);
        if (mode == 0) {
            for (int c = cur_col; c < g_cols; c++) cell_blank(cur_row, c);
            clear_region_rows(cur_row + 1, g_rows - 1);
        } else if (mode == 1) {
            clear_region_rows(0, cur_row - 1);
            for (int c = 0; c <= cur_col && c < g_cols; c++) cell_blank(cur_row, c);
        } else {
            clear_region_rows(0, g_rows - 1);
        }
        screen_dirty = 1; break;
    }
    case 'K': {
        int mode = csi_p(0, 0);
        if (mode == 0) for (int c = cur_col; c < g_cols; c++) cell_blank(cur_row, c);
        else if (mode == 1) for (int c = 0; c <= cur_col && c < g_cols; c++) cell_blank(cur_row, c);
        else for (int c = 0; c < g_cols; c++) cell_blank(cur_row, c);
        screen_dirty = 1; break;
    }
    case 'L': n = csi_p(0, 1); if (cur_row >= scroll_top && cur_row <= scroll_bottom) scroll_down(cur_row, scroll_bottom, n); wrap_pending = 0; screen_dirty = 1; break;
    case 'M': n = csi_p(0, 1); if (cur_row >= scroll_top && cur_row <= scroll_bottom) scroll_up(cur_row, scroll_bottom, n); wrap_pending = 0; screen_dirty = 1; break;
    case 'P': n = csi_p(0, 1); if (n > g_cols - cur_col) n = g_cols - cur_col;
        for (int c = cur_col; c < g_cols; c++) {
            if (c + n < g_cols) *cell_at(cur_row, c) = *cell_at(cur_row, c + n);
            else cell_blank(cur_row, c);
        }
        screen_dirty = 1; break;
    case '@': n = csi_p(0, 1); if (n > g_cols - cur_col) n = g_cols - cur_col;
        for (int c = g_cols - 1; c >= cur_col; c--) {
            if (c - n >= cur_col) *cell_at(cur_row, c) = *cell_at(cur_row, c - n);
            else cell_blank(cur_row, c);
        }
        screen_dirty = 1; break;
    case 'X': n = csi_p(0, 1); for (int c = cur_col; c < cur_col + n && c < g_cols; c++) cell_blank(cur_row, c); screen_dirty = 1; break;
    case 'S': n = csi_p(0, 1); scroll_up(scroll_top, scroll_bottom, n); break;
    case 'T': n = csi_p(0, 1); scroll_down(scroll_top, scroll_bottom, n); break;
    case 'r': {
        int t = csi_p(0, 1) - 1;
        int b = csi_p(1, g_rows) - 1;
        if (t < 0) t = 0;
        if (b >= g_rows) b = g_rows - 1;
        if (t < b) { scroll_top = t; scroll_bottom = b; }
        cur_row = 0; cur_col = 0; wrap_pending = 0; screen_dirty = 1; break;
    }
    case 's': saved_row = cur_row; saved_col = cur_col; break;
    case 'u':
        if (csi_private == 0) {
            cur_row = saved_row; cur_col = saved_col; wrap_pending = 0; screen_dirty = 1;
        } else if (csi_private == '?') {
            reply_str("\x1b[?0u");
        }
        break;
    case 'm': handle_sgr(); break;
    case 'n': {
        int mode = csi_p(0, 0);
        if (mode == 5) reply_str("\x1b[0n");
        else if (mode == 6) reply_fmt("\x1b[%d;%dR", cur_row + 1, cur_col + 1);
        break;
    }
    case 'c':
        if (csi_private == '>') reply_str("\x1b[>0;0;0c");
        else if (csi_private == 0) reply_str("\x1b[?62;22c");
        break;
    case 'h': case 'l': {
        int set = (final == 'h');
        if (csi_private == '?') {
            for (int i = 0; i < csi_nparams; i++) {
                if (csi_params[i] == 25) { cursor_visible = set; screen_dirty = 1; }
            }
        }
        break;
    }
    case 'p':
        if (csi_private == '?' && csi_inter == '$') {
            int mode = csi_p(0, 0);
            int status = (mode == 25) ? (cursor_visible ? 1 : 2) : 2;
            reply_fmt("\x1b[?%d;%d$y", mode, status);
        }
        break;
    case 'q':
        if (csi_private == '>') reply_str("\x1bP>|patiphone(1.0)\x1b\\");
        break;
    default:
        break;
    }
}

static void osc_finish(void) {
    osc_buf[osc_len] = '\0';
    if (strncmp(osc_buf, "11;", 3) == 0 && strchr(osc_buf, '?')) {
        reply_str("\x1b]11;rgb:0b0b/1313/1e1e\x07");
    } else if (strncmp(osc_buf, "10;", 3) == 0 && strchr(osc_buf, '?')) {
        reply_str("\x1b]10;rgb:f5f5/f5f5/f5f5\x07");
    } else if (strncmp(osc_buf, "12;", 3) == 0 && strchr(osc_buf, '?')) {
        reply_str("\x1b]12;rgb:f5f5/f5f5/f5f5\x07");
    }
    osc_len = 0;
}

static void emit_codepoint(uint32_t cp) {
    uint32_t m = map_unicode(cp);
    if (m == 0) return;
    if (m == '\n') { newline_down(); return; }
    if (m == '\r') { cur_col = 0; wrap_pending = 0; screen_dirty = 1; return; }
    if (m == '\b') { if (cur_col > 0) cur_col--; wrap_pending = 0; screen_dirty = 1; return; }
    if (m == '\t') {
        int next = (cur_col + 8) & ~7;
        if (next >= g_cols) next = g_cols - 1;
        cur_col = next; wrap_pending = 0; screen_dirty = 1; return;
    }
    if (m < 32 || m == 127) return;
    put_cell(m);
}

static void feed_byte(uint8_t b) {
    if (parse_state == 0) {
        if (b == 0x1B) { parse_state = 1; return; }
        if (b == 0x9B) {
            parse_state = 2; csi_private = 0; csi_inter = 0; csi_nparams = 0; csi_cur = 0; csi_have = 0;
            return;
        }
        if (b < 0x20 || b == 0x7F) { emit_codepoint(b); return; }
        if (u8_need == 0) {
            if (b < 0x80) { emit_codepoint(b); }
            else if ((b & 0xE0) == 0xC0) { u8_cp = b & 0x1F; u8_need = 1; }
            else if ((b & 0xF0) == 0xE0) { u8_cp = b & 0x0F; u8_need = 2; }
            else if ((b & 0xF8) == 0xF0) { u8_cp = b & 0x07; u8_need = 3; }
            else emit_codepoint('?');
        } else {
            if ((b & 0xC0) != 0x80) { u8_need = 0; emit_codepoint('?'); return; }
            u8_cp = (u8_cp << 6) | (b & 0x3F);
            if (--u8_need == 0) emit_codepoint(u8_cp);
        }
        return;
    }
    if (parse_state == 1) {
        if (b == '[') {
            parse_state = 2; csi_private = 0; csi_inter = 0; csi_nparams = 0; csi_cur = 0; csi_have = 0;
        } else if (b == ']') {
            parse_state = 3; osc_len = 0;
        } else if (b == 'P') {
            parse_state = 5;
        } else if (b == '(' || b == ')' || b == '*' || b == '+' || b == '-' || b == '/' || b == '#') {
            parse_state = 7;
        } else if (b == '7') { saved_row = cur_row; saved_col = cur_col; parse_state = 0; }
        else if (b == '8') { cur_row = saved_row; cur_col = saved_col; wrap_pending = 0; screen_dirty = 1; parse_state = 0; }
        else if (b == 'M') { if (cur_row == scroll_top) scroll_down(scroll_top, scroll_bottom, 1); else if (cur_row > 0) cur_row--; screen_dirty = 1; parse_state = 0; }
        else if (b == 'D') { newline_down(); parse_state = 0; }
        else if (b == 'E') { cur_col = 0; newline_down(); parse_state = 0; }
        else if (b == 'c') { cur_fg = DEFAULT_FG; cur_bg = DEFAULT_BG; cur_attr = 0; cursor_visible = 1; ekran_temizle(); parse_state = 0; }
        else parse_state = 0;
        return;
    }
    if (parse_state == 2) {
        if (b >= '0' && b <= '9') {
            csi_cur = csi_cur * 10 + (b - '0');
            if (csi_cur > 65535) csi_cur = 65535;
            csi_have = 1;
        } else if (b == ';') {
            if (csi_nparams < 16) csi_params[csi_nparams++] = csi_have ? csi_cur : 0;
            csi_cur = 0; csi_have = 0;
        } else if (b == '?' || b == '>' || b == '<' || b == '=') {
            if (csi_nparams == 0 && !csi_have && csi_private == 0) csi_private = b;
            else { parse_state = 0; }
        } else if (b >= 0x20 && b <= 0x2F) {
            csi_inter = b;
        } else if (b >= 0x40 && b <= 0x7E) {
            if (csi_have || csi_nparams > 0) {
                if (csi_nparams < 16) csi_params[csi_nparams++] = csi_have ? csi_cur : 0;
            }
            csi_execute(b);
            parse_state = 0;
        } else {
            parse_state = 0;
        }
        return;
    }
    if (parse_state == 3) {
        if (b == 0x07) { osc_finish(); parse_state = 0; return; }
        if (b == 0x1B) { parse_state = 4; return; }
        if (osc_len < (int)sizeof(osc_buf) - 1) osc_buf[osc_len++] = (char)b;
        return;
    }
    if (parse_state == 4) {
        if (b == '\\') { osc_finish(); parse_state = 0; }
        else { parse_state = 0; }
        return;
    }
    if (parse_state == 5) {
        if (b == 0x1B) parse_state = 6;
        return;
    }
    if (parse_state == 6) {
        if (b == '\\') parse_state = 0;
        else if (b != 0x1B) parse_state = 5;
        return;
    }
    if (parse_state == 7) {
        parse_state = 0;
        return;
    }
}

// renderer

static void render_cell(int r, int c) {
    Cell *p = cell_at(r, c);
    uint32_t fg = p->fg, bg = p->bg;
    if (p->attr & ATTR_REVERSE) { uint32_t t = fg; fg = bg; bg = t; }
    if (p->attr & ATTR_DIM) {
        uint32_t rr = ((fg >> 16) & 0xFF) * 3 / 5;
        uint32_t gg = ((fg >> 8) & 0xFF) * 3 / 5;
        uint32_t bb = (fg & 0xFF) * 3 / 5;
        fg = 0xFF000000u | (rr << 16) | (gg << 8) | bb;
    }
    int is_cursor = cursor_visible && r == cur_row && c == cur_col;
    uint32_t fg_hw = fb_color(fg), bg_hw = fb_color(bg);
    if (is_cursor) { uint32_t t = fg_hw; fg_hw = bg_hw; bg_hw = t; }

    uint32_t x0 = KENAR_X + (uint32_t)c * CELL_W;
    uint32_t y0 = KENAR_Y + (uint32_t)r * CELL_H;
    if (x0 + CELL_W > fb_w || y0 + CELL_H > fb_h) return;

    for (uint32_t dy = 0; dy < CELL_H; dy++) {
        uint32_t *row = fb_ptr + (size_t)(y0 + dy) * fb_stride + x0;
        for (uint32_t dx = 0; dx < CELL_W; dx++) row[dx] = bg_hw;
    }

    uint32_t ch = p->ch;
    if (ch >= 32 && ch <= 127) {
        const uint8_t *g = font8x8[ch - 32];
        for (uint32_t gr = 0; gr < 8; gr++) {
            uint8_t bits = g[gr];
            for (uint32_t gc = 0; gc < 8; gc++) {
                if (bits & (1 << gc)) {
                    for (uint32_t sy = 0; sy < OLCEK; sy++) {
                        uint32_t *row = fb_ptr + (size_t)(y0 + gr * OLCEK + sy) * fb_stride + x0 + gc * OLCEK;
                        for (uint32_t sx = 0; sx < OLCEK; sx++) row[sx] = fg_hw;
                    }
                }
            }
        }
    }
    if (p->attr & ATTR_UNDERLINE) {
        for (uint32_t dy = CELL_H - OLCEK; dy < CELL_H; dy++) {
            uint32_t *row = fb_ptr + (size_t)(y0 + dy) * fb_stride + x0;
            for (uint32_t dx = 0; dx < GLYPH_W; dx++) row[dx] = fg_hw;
        }
    }
}

static void screen_render(void) {
    if (!fb_ptr) return;
    for (int r = 0; r < g_rows; r++)
        for (int c = 0; c < g_cols; c++)
            render_cell(r, c);
    ekran_yenile();
}

int main(void) {
    mkdir("/proc", 0755);
    mkdir("/sys", 0755);
    mkdir("/dev", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("sysfs", "/sys", "sysfs", 0, NULL);
    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);

    mkdir("/dev/pts", 0755);
    mount("devpts", "/dev/pts", "devpts", 0, "gid=5,mode=620,ptmxmode=666");
    mkdir("/dev/graphics", 0755);
    mknod("/dev/graphics/fb0", S_IFCHR | 0666, makedev(29, 0));
    mknod("/dev/fb0", S_IFCHR | 0666, makedev(29, 0));
    mknod("/dev/ptmx", S_IFCHR | 0666, makedev(5, 2));

    usb_acm_console();

    fb_fd = open("/dev/graphics/fb0", O_RDWR);
    if (fb_fd < 0) fb_fd = open("/dev/fb0", O_RDWR);

    if (fb_fd >= 0) {
        struct fb_fix_screeninfo finfo;
        memset(&finfo, 0, sizeof(finfo));
        memset(&vinfo, 0, sizeof(vinfo));
        if (ioctl(fb_fd, FBIOGET_VSCREENINFO, &vinfo) == 0) {
            fb_w = vinfo.xres;
            fb_h = vinfo.yres;
        }
        fb_bpp = vinfo.bits_per_pixel > 0 ? vinfo.bits_per_pixel : 32;
        uint32_t bpp_bayt = (uint32_t)(fb_bpp / 8);
        if (bpp_bayt == 0) bpp_bayt = 4;
        uint32_t satir_bayt = fb_w * bpp_bayt;
        if (ioctl(fb_fd, FBIOGET_FSCREENINFO, &finfo) == 0 && finfo.line_length > 0) {
            fb_stride = finfo.line_length / bpp_bayt;
            satir_bayt = finfo.line_length;
        } else {
            fb_stride = fb_w;
        }
        size_t sz = (size_t)satir_bayt * (size_t)fb_h;
        void *m = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fb_fd, 0);
        if (m != MAP_FAILED) fb_ptr = (uint32_t *)m;
    }

    g_cols = (int)((fb_w - 2 * KENAR_X) / CELL_W);
    g_rows = (int)((fb_h - KENAR_Y - 40) / CELL_H);
    if (g_cols < 20) g_cols = 20;
    if (g_cols > MAX_COLS) g_cols = MAX_COLS;
    if (g_rows < 10) g_rows = 10;
    if (g_rows > MAX_ROWS) g_rows = MAX_ROWS;

    mkdir("/etc", 0755);
    mkdir("/etc/mauvyd", 0755);
    FILE *cf = fopen("/etc/mauvyd/cols", "w");
    if (cf) {
        fprintf(cf, "%d\n", g_cols);
        fclose(cf);
    }
    chmod("/etc/mauvyd/cols", 0644);

    if (fb_ptr) {
        uint32_t bg = fb_color(DEFAULT_BG);
        for (uint32_t y = 0; y < fb_h; y++) {
            uint32_t *row = fb_ptr + (size_t)y * fb_stride;
            for (uint32_t x = 0; x < fb_stride; x++) row[x] = bg;
        }
        ust_bar_ciz();
    }
    ekran_temizle();
    screen_render();

    int cfd = open("/dev/tty0", O_RDWR | O_NOCTTY);
    if (cfd >= 0) {
        ioctl(cfd, VT_ACTIVATE, 1);
        ioctl(cfd, KDSETMODE, KD_GRAPHICS);
        close(cfd);
    }

    int master_fd = -1, slave_fd = -1;
    struct winsize ws;
    memset(&ws, 0, sizeof(ws));
    ws.ws_row = (uint16_t)g_rows;
    ws.ws_col = (uint16_t)g_cols;
    ws.ws_xpixel = (uint16_t)fb_w;
    ws.ws_ypixel = (uint16_t)fb_h;
    if (openpty(&master_fd, &slave_fd, NULL, NULL, &ws) == 0) {
        g_master_fd = master_fd;
        pid_t pid = fork();
        if (pid == 0) {
            close(master_fd);
            g_master_fd = -1;
            setsid();
            ioctl(slave_fd, TIOCSCTTY, 0);
            dup2(slave_fd, STDIN_FILENO);
            dup2(slave_fd, STDOUT_FILENO);
            dup2(slave_fd, STDERR_FILENO);
            if (slave_fd > 2) close(slave_fd);
            char *argv[] = { "/sbin/init", NULL };
            execv("/sbin/init", argv);
            _exit(1);
        }
        close(slave_fd);
        int fl = fcntl(master_fd, F_GETFL, 0);
        if (fl >= 0) fcntl(master_fd, F_SETFL, fl | O_NONBLOCK);
    }

    struct pollfd pfds[17];
    int nfds = 0;
    if (master_fd >= 0) {
        pfds[nfds].fd = master_fd;
        pfds[nfds].events = POLLIN;
        nfds++;
    }
    for (int i = 0; i < 16; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int efd = open(path, O_RDONLY | O_NONBLOCK);
        if (efd >= 0) {
            pfds[nfds].fd = efd;
            pfds[nfds].events = POLLIN;
            nfds++;
        }
    }

    spawn_launcher();

    char buf[2048];
    while (1) {
        int r = poll(pfds, (nfds_t)nfds, 100);
        if (r > 0) {
            for (int i = 0; i < nfds; i++) {
                if (pfds[i].revents & (POLLHUP | POLLERR | POLLNVAL)) {
                    if (pfds[i].fd == master_fd) {
                        pfds[i].fd = -1;
                    }
                    if (!(pfds[i].revents & POLLIN)) continue;
                }
                if (!(pfds[i].revents & POLLIN)) continue;
                if (pfds[i].fd == master_fd) {
                    for (;;) {
                        ssize_t n = read(master_fd, buf, sizeof(buf));
                        if (n > 0) {
                            for (ssize_t k = 0; k < n; k++) feed_byte((uint8_t)buf[k]);
                            continue;
                        }
                        if (n < 0 && errno == EINTR) continue;
                        break;
                    }
                } else {
                    struct input_event ev;
                    while (read(pfds[i].fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                        if (ev.type == EV_KEY && ev.value == 1) {
                            if (ev.code == KEY_VOLUMEUP || ev.code == KEY_VOLUMEDOWN) {
                                sync();
                                reboot(RB_AUTOBOOT);
                            }
                        }
                        touch_input_event(&ev);
                    }
                }
            }
        }
        int wstatus;
        pid_t wpid;
        while ((wpid = waitpid(-1, &wstatus, WNOHANG)) > 0) {
            if (wpid == g_launcher_pid) {
                g_launcher_pid = -1;
                screen_dirty = 1;
            }
        }
        if (screen_dirty && g_launcher_pid <= 0) {
            screen_dirty = 0;
            screen_render();
        }
    }
    return 0;
}
