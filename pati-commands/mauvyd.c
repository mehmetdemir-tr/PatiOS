#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <fcntl.h>
#include <net/if.h>
#include <arpa/inet.h>
#include <linux/route.h>
#include <signal.h>
#include <sys/stat.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <linux/fb.h>
#include <pthread.h>

#include "mauvyd-headers/mauvyd.h"
#include "mauvyd-headers/pcg.h"


#define C_RESET "\033[0m"
#define C_BOLD  "\033[1m"
#define C_DIM   "\033[2m"
#define C_GREEN "\033[0;32m"
#define C_RED   "\033[0;31m"
#define C_CYAN  "\033[0;36m"
#define C_YELL  "\033[0;33m"

static int ui_forced_cols(void) {
    FILE *f = fopen("/etc/mauvyd/cols", "r");
    if (!f) return 0;
    int c = 0;
    if (fscanf(f, "%d", &c) != 1) c = 0;
    fclose(f);
    return (c > 0 && c < 1000) ? c : 0;
}

static int open_fb0(int flags) {
    int fd = open("/dev/fb0", flags);
    if (fd < 0) fd = open("/dev/graphics/fb0", flags);
    return fd;
}

static int fb_cols(void) {
    int x = 0, y = 0;
    /* Prefer FBIOGET_VSCREENINFO: on MTK fb0 (1080x2400 AMOLED) xres is the
     * real display width, while virtual_size may report a larger virtual
     * buffer. fbcon uses an 8x16 font, so each column is 8 pixels wide. */
    int fd = open_fb0(O_RDWR);
    if (fd >= 0) {
        struct fb_var_screeninfo vi;
        memset(&vi, 0, sizeof(vi));
        if (ioctl(fd, FBIOGET_VSCREENINFO, &vi) == 0 && vi.xres > 0)
            x = (int)vi.xres;
        close(fd);
    }
    if (x <= 0) {
        FILE *f = fopen("/sys/class/graphics/fb0/virtual_size", "r");
        if (f) {
            if (fscanf(f, "%d,%d", &x, &y) != 2) x = 0;
            fclose(f);
        }
    }
    if (x <= 0) return 0;
    int cols = x / 8;
    if (cols < 20) return 0;
    if (cols > 500) cols = 500;
    return cols;
}

/* MediaTek command-mode AMOLED panels need an explicit pan-display to push
 * framebuffer memory to the panel; fbcon does not do that per character. */
static void fb_refresh_once(void) {
    int fd = open_fb0(O_RDWR);
    if (fd < 0) return;
    struct fb_var_screeninfo vi;
    memset(&vi, 0, sizeof(vi));
    if (ioctl(fd, FBIOGET_VSCREENINFO, &vi) == 0)
        ioctl(fd, FBIOPAN_DISPLAY, &vi);
    close(fd);
}

static void *fb_refresh_thread(void *arg) {
    (void)arg;
    int fd = open_fb0(O_RDWR);
    if (fd < 0) return NULL;
    for (;;) {
        struct fb_var_screeninfo vi;
        memset(&vi, 0, sizeof(vi));
        if (ioctl(fd, FBIOGET_VSCREENINFO, &vi) == 0)
            ioctl(fd, FBIOPAN_DISPLAY, &vi);
        usleep(120000);
    }
    close(fd);
    return NULL;
}

static int open_console_tty(void) {
    int fd = open("/dev/tty1", O_RDWR | O_NOCTTY);
    if (fd < 0) fd = open("/dev/tty0", O_RDWR | O_NOCTTY);
    if (fd < 0) fd = open("/dev/tty", O_RDWR | O_NOCTTY);
    if (fd < 0) fd = open("/dev/console", O_RDWR | O_NOCTTY);
    if (fd < 0) fd = open("/dev/ttyAMA0", O_RDWR | O_NOCTTY);
    return fd;
}

static void attach_console_tty(void) {
    setsid();
    int ttyfd = open_console_tty();
    if (ttyfd >= 0) {
        /* Steal VT1 from mauvyd's session so fish gets /dev/tty
         * and job control on the framebuffer console. */
        if (ioctl(ttyfd, TIOCSCTTY, 1) != 0)
            ioctl(ttyfd, TIOCSCTTY, 0);
        dup2(ttyfd, STDIN_FILENO);
        dup2(ttyfd, STDOUT_FILENO);
        dup2(ttyfd, STDERR_FILENO);
        if (ttyfd > 2) close(ttyfd);
    }
}

static int term_cols(void) {
    int forced = ui_forced_cols();
    if (forced) return forced;

    int cols = 0;
    struct winsize w;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &w) == 0 && w.ws_col > 0)
        cols = w.ws_col;

    int fb = fb_cols();
    if (fb > cols) cols = fb;

    if (cols <= 0) cols = 80;
    return cols;
}

static int ui_width(void) {
    int c = term_cols();
    int w = c - 4;
    if (w > 72) w = 72;
    if (w < 36) w = 36;
    return w;
}

static int ui_left(void) {
    int left = (term_cols() - ui_width()) / 2;
    return left > 0 ? left : 0;
}

static void ui_pad(void) {
    for (int i = 0; i < ui_left(); i++) putchar(' ');
}

static void ui_center(const char *s) {
    int pad = ui_left() + (ui_width() - (int)strlen(s)) / 2;
    if (pad < 0) pad = 0;
    for (int i = 0; i < pad; i++) putchar(' ');
    printf("%s\n", s);
}

static void ui_art(void) {
    static const char *art[] = {
        "        ..                :",
        "        +%*=+         +==%%%",
        "        +%*===%      #==+%%+",
        "        +%%%===%#%%%+==+%%+%",
        "        ++%===++==+====+=%=%",
        "        %+++====++++====+=+-",
        "        %=+=====++++=====+=%",
        "       %========+++=+======+=",
        "       %+==++%+======*%+===+%",
        "       %. .==++*====%+===.  %",
        "       +--..:=+======== .---%",
        "        @:---.======+. ---@",
        "            %:..=+=:  -%",
        "              @ %%%. %",
        "                %%%*"
    };
    int n = (int)(sizeof(art) / sizeof(art[0]));

    int minlead = 1 << 20, maxend = 0;
    for (int i = 0; i < n; i++) {
        int len = (int)strlen(art[i]);
        int lead = (int)strspn(art[i], " ");
        if (lead >= len) continue;         
        if (lead < minlead) minlead = lead;
        if (len > maxend) maxend = len;
    }
    if (minlead > maxend) minlead = 0;
    int inkw = maxend - minlead;

    int pad = ui_left() + (ui_width() - inkw) / 2;
    if (pad < 0) pad = 0;
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < pad; j++) putchar(' ');
        printf("%s\n", art[i] + minlead);
    }
}

static void ui_banner(void) {
    printf("%s", C_RED);
    ui_art();
    printf("%s", C_RESET);
    printf("%s", C_BOLD);
    ui_center("PatiOS \"Watermelon\"  --  mauvyd");
    printf("%s", C_RESET);
    printf("%s", C_DIM);
    ui_center("codename: sakir  |  service manager");
    printf("%s", C_RESET);
}

static void ui_section(const char *title) {
    printf("\n%s", C_BOLD);
    ui_center(title);
    printf("%s", C_RESET);
}

static void ui_note(const char *msg) {
    ui_pad();
    printf("  %s%s%s\n", C_DIM, msg, C_RESET);
}

static void ui_warn(const char *msg) {
    ui_pad();
    printf("  %s[!] %s%s\n", C_YELL, msg, C_RESET);
}

static void ui_task_begin(const char *label) {
    int dots = ui_width() - (int)strlen(label) - 12;
    if (dots < 2) dots = 2;
    ui_pad();
    printf("  %s ", label);
    printf("%s", C_DIM);
    for (int i = 0; i < dots; i++) putchar('.');
    printf("%s ", C_RESET);
    fflush(stdout);
}

static void ui_task_end(int ok) {
    if (ok)
        printf("%s[  OK  ]%s\n", C_GREEN, C_RESET);
    else
        printf("%s[ FAIL ]%s\n", C_RED, C_RESET);
    fflush(stdout);
    fb_refresh_once();
}

static void log_status(const char *msg, int ok) {
    ui_task_begin(msg);
    ui_task_end(ok);
    usleep(60000);
}

static void log_status_err(const char *msg, int ok, int err) {
    log_status(msg, ok);
    if (!ok) {
        char note[192];
        snprintf(note, sizeof(note), "hata: %s", strerror(err ? err : EIO));
        ui_note(note);
    }
}

static void quiet_kernel_logs(void) {
    FILE *k = fopen("/proc/sys/kernel/printk", "w");
    if (!k) return;
    fputs("1 4 1 7\n", k);
    fclose(k);
}

static int ui_box_inner(void) {
    int inner = ui_width() - 4;
    if (inner < 26) inner = 26;
    return inner;
}

static void ui_box_rule(void) {
    int inner = ui_box_inner();
    ui_pad();
    putchar('+');
    for (int i = 0; i < inner + 2; i++) putchar('-');
    printf("+\n");
}

static void ui_box_line(const char *fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    int inner = ui_box_inner();
    ui_pad();
    printf("| %-*.*s |\n", inner, inner, buf);
}

#define CONFIG_DIR "/etc/mauvyd"
#define DEFAULT_PATH "/bin:/sbin:/usr/bin:/usr/sbin:/pcg-startup:/lib/paticommands"
#define OS_NAME "PatiOS"

Service service_table[MAX_SERVICES];
int service_count = 0;
int console_owned = 0;
sigset_t block_mask, old_mask;

void setup_network(void);
void sigchld_handler(int sig);
void* start_control_socket(void* arg);
int is_running(const char *name);
void spawn_service(int idx);
void resolve_and_start(int idx);
void start_services(struct dirent **namelist, int n);
void sync_paticommands(void);

static void boot_screen(void) {
    mkdir("/proc", 0755);
    int r_proc = mount("proc", "/proc", "proc", 0, NULL);
    int e_proc = errno;
    int proc_ok = (r_proc == 0 || e_proc == EBUSY || access("/proc/self/stat", R_OK) == 0);

    mkdir("/sys", 0755);
    int r_sys = mount("sysfs", "/sys", "sysfs", 0, NULL);
    int e_sys = errno;
    int sys_ok = (r_sys == 0 || e_sys == EBUSY || access("/sys/class", R_OK) == 0);

    quiet_kernel_logs();

    printf("\033[H\033[J");
    printf("\033[?25l");
    ui_banner();
    ui_section("System initialization");
    log_status_err("Mounting procfs", proc_ok, e_proc);
    log_status_err("Mounting sysfs", sys_ok, e_sys);

    ui_section("Storage");

    mkdir("/tmp", 01777);
    mount("tmpfs", "/tmp", "tmpfs", 0, "size=16M,mode=1777");

    mkdir("/data", 0755);
    mkdir("/data/paticommands", 0755);
    int ret = mount("/dev/vda1", "/data", "ext4", 0, NULL);
    int e_data = errno;
    if (ret == 0) {
        log_status("Mounting persistent storage", 1);
        sync_paticommands();
    } else if (e_data == EBUSY) {
        log_status("Mounting persistent storage", 1);
    } else {
        log_status_err("Mounting persistent storage", 0, e_data);
    }
    char hostname_buf[256] = "sakir";
    FILE *hf = fopen("/etc/hostname", "r");
    if (hf) {
        if (fgets(hostname_buf, sizeof(hostname_buf), hf)) {
            hostname_buf[strcspn(hostname_buf, "\n")] = '\0';
        }
        fclose(hf);
    }
    sethostname(hostname_buf, strlen(hostname_buf));
    putenv("PATH=" DEFAULT_PATH);

    mkdir("/dev/imeidata", 0755);
    mkdir("/dev/imeidata/efs_current", 0755);
    mkdir("/dev/imeidata/efs_backup", 0755);
    int r_efs1 = mount("/dev/vda2", "/dev/imeidata/efs_current", "ext4", 0, NULL);
    int e_efs1 = errno;
    log_status_err("Mounting EFS active storage", r_efs1 == 0 || e_efs1 == EBUSY, e_efs1);

    int r_efs2 = mount("/dev/vda3", "/dev/imeidata/efs_backup", "ext4", MS_RDONLY, NULL);
    int e_efs2 = errno;
    log_status_err("Mounting EFS backup storage (ro)", r_efs2 == 0 || e_efs2 == EBUSY, e_efs2);

    FILE *rf = fopen("/etc/resolv.conf", "w");
    if (rf) {
        fprintf(rf, "nameserver 8.8.8.8\nnameserver 1.1.1.1\n");
        fclose(rf);
    }

    putenv("TERM=xterm-256color");
    putenv("HOME=/tmp");

    FILE *iss = fopen("/etc/issue", "w");
    if (iss) {
        fprintf(iss, "PatiOS 3.0 (Watermelon)\n");
        fclose(iss);
    }

    fflush(stdout);
    fb_refresh_once();
    usleep(120000);
}

void setup_network() {
    ui_section("Network");

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        log_status("Configuring network (eth0)", 0);
        return;
    }

    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, "eth0", IFNAMSIZ);
    ioctl(fd, SIOCGIFFLAGS, &ifr);
    ifr.ifr_flags = IFF_UP | IFF_RUNNING;
    ioctl(fd, SIOCSIFFLAGS, &ifr);

    struct sockaddr_in *addr = (struct sockaddr_in *)&ifr.ifr_addr;
    addr->sin_family = AF_INET;
    inet_pton(AF_INET, "10.0.2.15", &addr->sin_addr);
    ioctl(fd, SIOCSIFADDR, &ifr);

    inet_pton(AF_INET, "255.255.255.0", &addr->sin_addr);
    ioctl(fd, SIOCSIFNETMASK, &ifr);

    struct rtentry route;
    memset(&route, 0, sizeof(route));
    struct sockaddr_in *gw = (struct sockaddr_in *)&route.rt_gateway;
    gw->sin_family = AF_INET;
    inet_pton(AF_INET, "10.0.2.2", &gw->sin_addr);
    struct sockaddr_in *dst = (struct sockaddr_in *)&route.rt_dst;
    dst->sin_family = AF_INET;
    dst->sin_addr.s_addr = INADDR_ANY;
    struct sockaddr_in *mask = (struct sockaddr_in *)&route.rt_genmask;
    mask->sin_family = AF_INET;
    mask->sin_addr.s_addr = INADDR_ANY;
    route.rt_flags = RTF_UP | RTF_GATEWAY;
    route.rt_dev = "eth0";
    ioctl(fd, SIOCADDRT, &route);
    close(fd);

    FILE *resolv = fopen("/etc/resolv.conf", "w");
    if (resolv) {
        fprintf(resolv, "nameserver 8.8.8.8\n");
        fclose(resolv);
    }
    log_status("Configuring network (eth0)", 1);
    ui_note("address: 10.0.2.15/24  gateway: 10.0.2.2");
}

void sync_paticommands() {
    DIR *d = opendir("/data/paticommands");
    if (!d) { printf("[BILGI]: /data/paticommands bulunamadı.\n"); return; }
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        char kaynak[512], hedef[512];
        snprintf(kaynak, sizeof(kaynak), "/data/paticommands/%s", ent->d_name);
        snprintf(hedef, sizeof(hedef), "/lib/paticommands/%s", ent->d_name);
        struct stat st;
        if (stat(kaynak, &st) == 0 && S_ISREG(st.st_mode)) {
            int in = open(kaynak, O_RDONLY);
            int out = open(hedef, O_WRONLY | O_CREAT | O_TRUNC, 0755);
            if (in >= 0 && out >= 0) {
                char buf[4096]; ssize_t n;
                while ((n = read(in, buf, sizeof(buf))) > 0) write(out, buf, n);
                printf("[TAMAM]: %s kopyalandi.\n", ent->d_name);
            }
            if (in >= 0) close(in);
            if (out >= 0) close(out);
        }
    }
    closedir(d);
}

void sigchld_handler(int sig) {
    (void)sig;
    int status;
    pid_t dead_pid;
    while ((dead_pid = waitpid(-1, &status, WNOHANG)) > 0) {
        for (int i = 0; i < service_count; i++) {
            if (service_table[i].pid == dead_pid && service_table[i].restart) {
                sleep(1);
                pid_t new_pid = fork();
                if (new_pid == 0) {
                    if (service_table[i].watch) {
                        attach_console_tty();
                    }
                    char *argv[32] = {0};
                    argv[0] = service_table[i].location;
                    char tmp[512];
                    strncpy(tmp, service_table[i].args_str, 511);
                    char *token = strtok(tmp, " ");
                    int j = 1;
                    while (token && j < 31) { argv[j++] = token; token = strtok(NULL, " "); }
                    execv(service_table[i].location, argv);
                    exit(1);
                }
                service_table[i].pid = new_pid;
            }
        }
    }
}

void* start_control_socket(void* arg) {
    (void)arg;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return NULL;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, "/run/mauvyd.sock", sizeof(addr.sun_path) - 1);
    addr.sun_path[sizeof(addr.sun_path) - 1] = '\0';

    unlink("/run/mauvyd.sock");
    mkdir("/run", 0755);

    if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) return NULL;
    listen(fd, 5);

    while (1) {
        int client = accept(fd, NULL, NULL);
        if (client < 0) continue;

        char buf[256] = {0};
        ssize_t n = read(client, buf, sizeof(buf) - 1);
        if (n <= 0) { close(client); continue; }
        buf[n] = '\0';
        if (buf[n-1] == '\n') buf[n-1] = '\0';

        if (strcmp(buf, "status") == 0) {
            for (int i = 0; i < service_count; i++) {
                char line[512];
                int alive = (service_table[i].pid > 0 && kill(service_table[i].pid, 0) == 0);
                snprintf(line, sizeof(line), "%s (%s): %s (pid %d) restart=%s\n",
                    service_table[i].name,
                    service_table[i].location,
                    alive ? "running" : "dead",
                    service_table[i].pid,
                    service_table[i].restart ? "on" : "off");
                write(client, line, strlen(line));
            }

        } else if (strncmp(buf, "start ", 6) == 0) {
            char *name = buf + 6;
            if (*name == '\0') {
                write(client, "Error: service name required.\n", 30);
                close(client); continue;
            }
            int idx = -1;
            for (int i = 0; i < service_count; i++)
                if (strcmp(service_table[i].name, name) == 0) { idx = i; break; }
            if (idx < 0) {
                char resp[512]; snprintf(resp, sizeof(resp), "Service '%s' not found.\n", name);
                write(client, resp, strlen(resp));
            } else if (service_table[idx].pid > 0 && kill(service_table[idx].pid, 0) == 0) {
                char resp[512]; snprintf(resp, sizeof(resp), "%s is already running (pid %d).\n", name, service_table[idx].pid);
                write(client, resp, strlen(resp));
            } else {
                spawn_service(idx);
                char resp[512]; snprintf(resp, sizeof(resp), "Starting %s (pid %d)...\n", name, service_table[idx].pid);
                write(client, resp, strlen(resp));
            }

        } else if (strncmp(buf, "stop ", 5) == 0) {
            char *name = buf + 5;
            if (*name == '\0') {
                write(client, "Error: service name required.\n", 30);
                close(client); continue;
            }
            int found = 0;
            for (int i = 0; i < service_count; i++) {
                if (strcmp(service_table[i].name, name) == 0) {
                    if (service_table[i].pid > 0) {
                        kill(service_table[i].pid, SIGTERM);
                        service_table[i].pid = 0;
                    }
                    char resp[512]; snprintf(resp, sizeof(resp), "Stopping %s..\n", name);
                    write(client, resp, strlen(resp));
                    found = 1; break;
                }
            }
            if (!found) {
                char resp[512]; snprintf(resp, sizeof(resp), "Service '%s' not found.\n", name);
                write(client, resp, strlen(resp));
            }

        } else if (strncmp(buf, "restart ", 9) == 0) {
            char *name = buf + 9;
            if (*name == '\0') {
                write(client, "Error: service name required.\n", 30);
                close(client); continue;
            }
            int idx = -1;
            for (int i = 0; i < service_count; i++)
                if (strcmp(service_table[i].name, name) == 0) { idx = i; break; }
            if (idx < 0) {
                char resp[512]; snprintf(resp, sizeof(resp), "Service '%s' not found.\n", name);
                write(client, resp, strlen(resp));
            } else {
                if (service_table[idx].pid > 0) {
                    kill(service_table[idx].pid, SIGTERM);
                    usleep(100000);
                }
                spawn_service(idx);
                char resp[512]; snprintf(resp, sizeof(resp), "Restarting %s (pid %d)...\n", name, service_table[idx].pid);
                write(client, resp, strlen(resp));
            }

        } else if (strncmp(buf, "log ", 4) == 0) {
            char *name = buf + 4;
            if (*name == '\0') {
                write(client, "Error: service name required.\n", 30);
                close(client); continue;
            }
            char logpath[256];
            snprintf(logpath, sizeof(logpath), "/tmp/%s.log", name);
            FILE *lf = fopen(logpath, "r");
            if (!lf) {
                char resp[512]; snprintf(resp, sizeof(resp), "No log file for '%s'.\n", name);
                write(client, resp, strlen(resp));
            } else {
                char lbuf[4096];
                size_t r;
                while ((r = fread(lbuf, 1, sizeof(lbuf), lf)) > 0)
                    write(client, lbuf, r);
                fclose(lf);
            }

        } else if (strncmp(buf, "enable ", 7) == 0) {
            char *name = buf + 7;
            if (*name == '\0') {
                write(client, "Error: service name required.\n", 30);
                close(client); continue;
            }
            int found = 0;
            for (int i = 0; i < service_count; i++) {
                if (strcmp(service_table[i].name, name) == 0) {
                    service_table[i].restart = 1;
                    char cfgpath[512];
                    snprintf(cfgpath, sizeof(cfgpath), "%s/%s.pcg", CONFIG_DIR, name);
                    pcg_write(cfgpath, "restart", "1");
                    char resp[512]; snprintf(resp, sizeof(resp), "Enabled auto-restart for %s.\n", name);
                    write(client, resp, strlen(resp));
                    found = 1; break;
                }
            }
            if (!found) {
                char resp[512]; snprintf(resp, sizeof(resp), "Service '%s' not found.\n", name);
                write(client, resp, strlen(resp));
            }

        } else if (strncmp(buf, "disable ", 8) == 0) {
            char *name = buf + 8;
            if (*name == '\0') {
                write(client, "Error: service name required.\n", 30);
                close(client); continue;
            }
            int found = 0;
            for (int i = 0; i < service_count; i++) {
                if (strcmp(service_table[i].name, name) == 0) {
                    service_table[i].restart = 0;
                    char cfgpath[512];
                    snprintf(cfgpath, sizeof(cfgpath), "%s/%s.pcg", CONFIG_DIR, name);
                    pcg_write(cfgpath, "restart", "0");
                    char resp[512]; snprintf(resp, sizeof(resp), "Disabled auto-restart for %s.\n", name);
                    write(client, resp, strlen(resp));
                    found = 1; break;
                }
            }
            if (!found) {
                char resp[512]; snprintf(resp, sizeof(resp), "Service '%s' not found.\n", name);
                write(client, resp, strlen(resp));
            }

        } else {
            write(client, "Available: status, start <s>, stop <s>, restart <s>, log <s>, enable <s>, disable <s>\n", 83);
        }

        close(client);
    }
    return NULL;
}

void start_services(struct dirent **namelist, int n) {
    ui_section("Services");

    for (int i = 0; i < n; i++) {
        struct dirent *entry = namelist[i];
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            free(namelist[i]); continue;
        }
        char service_name[64] = {0};
        strncpy(service_name, entry->d_name, sizeof(service_name) - 1);
        char *dot = strrchr(service_name, '.');
        if (dot) *dot = '\0';
        char fulldst[512];
        snprintf(fulldst, sizeof(fulldst), "%s/%s", CONFIG_DIR, entry->d_name);
        char location[256] = {0}, wait_str[16] = {0}, watch_str[16] = {0};
        char args_str[512] = {0}, depends_str[256] = {0}, restart_str[16] = {0};
        pcg_read(fulldst, "location", location, sizeof(location));
        pcg_read(fulldst, "wait", wait_str, sizeof(wait_str));
        pcg_read(fulldst, "watch", watch_str, sizeof(watch_str));
        pcg_read(fulldst, "args", args_str, sizeof(args_str));
        pcg_read(fulldst, "depends", depends_str, sizeof(depends_str));
        pcg_read(fulldst, "restart", restart_str, sizeof(restart_str));
        if (location[0] != '/') { free(namelist[i]); continue; }
        if (service_count >= MAX_SERVICES) { free(namelist[i]); continue; }
        service_table[service_count].pid = 0;
        strncpy(service_table[service_count].name, service_name, 63);
        strncpy(service_table[service_count].location, location, 255);
        strncpy(service_table[service_count].args_str, args_str, 511);
        strncpy(service_table[service_count].depends_str, depends_str, 255);
        service_table[service_count].restart = (strcmp(restart_str, "1") == 0);
        service_table[service_count].watch = (strcmp(watch_str, "1") == 0);
        service_table[service_count].visit_state = STATE_UNVISITED;
        service_count++;
        if (strcmp(watch_str, "1") == 0) {
            char note[320];
            snprintf(note, sizeof(note), "%s Karabaş tarafından izlenecek", location);
            ui_note(note);
        }
        free(namelist[i]);
    }
    sigemptyset(&block_mask);
    sigaddset(&block_mask, SIGCHLD);
    for (int i = 0; i < service_count; i++)
        if (service_table[i].visit_state == STATE_UNVISITED)
            resolve_and_start(i);
}

void spawn_service(int idx) {
    char fulldst[512];
    snprintf(fulldst, sizeof(fulldst), "%s/%s.pcg", CONFIG_DIR, service_table[idx].name);
    int owns_console = service_table[idx].watch;

    sigprocmask(SIG_BLOCK, &block_mask, &old_mask);
    pid_t pid = fork();
    if (pid == 0) {
        sigprocmask(SIG_SETMASK, &old_mask, NULL);
        if (owns_console) {
            attach_console_tty();
        } else {
            char logpath[256];
            snprintf(logpath, sizeof(logpath), "/tmp/%s.log", service_table[idx].name);
            int logfd = open(logpath, O_WRONLY | O_CREAT | O_APPEND, 0644);
            if (logfd >= 0) {
                dup2(logfd, STDOUT_FILENO);
                dup2(logfd, STDERR_FILENO);
                close(logfd);
            }
        }
        char *argv[32] = {0};
        argv[0] = service_table[idx].location;
        if (service_table[idx].args_str[0] != '\0') {
            char args_copy[512];
            strncpy(args_copy, service_table[idx].args_str, sizeof(args_copy) - 1);
            args_copy[sizeof(args_copy) - 1] = '\0';
            char *token = strtok(args_copy, " ");
            int j = 1;
            while (token && j < 31) { argv[j++] = token; token = strtok(NULL, " "); }
        }
        execv(service_table[idx].location, argv);
        perror("execv failed");
        exit(1);
    } else if (pid > 0) {
        service_table[idx].pid = pid;
        if (owns_console) console_owned = 1;
        sigprocmask(SIG_SETMASK, &old_mask, NULL);
        char wait_str[16] = {0};
        pcg_read(fulldst, "wait", wait_str, sizeof(wait_str));
        if (strcmp(wait_str, "1") == 0) {
            int status;
            waitpid(pid, &status, 0);
        }
    }
}

int is_running(const char *name) {
    for (int i = 0; i < service_count; i++) {
        if (strcmp(service_table[i].name, name) == 0) {
            if (service_table[i].pid <= 0) return 0;
            return (kill(service_table[i].pid, 0) == 0);
        }
    }
    return 0;
}

void resolve_and_start(int idx) {
    if (service_table[idx].visit_state == STATE_VISITING) {
        char msg[160];
        snprintf(msg, sizeof(msg), "Circular dependency: %s", service_table[idx].name);
        ui_warn(msg);
        return;
    }
    if (service_table[idx].visit_state == STATE_VISITED) return;
    service_table[idx].visit_state = STATE_VISITING;
    if (service_table[idx].depends_str[0] != '\0') {
        int dep_found = -1;
        for (int i = 0; i < service_count; i++)
            if (strcmp(service_table[i].name, service_table[idx].depends_str) == 0) { dep_found = i; break; }
        if (dep_found != -1) {
            resolve_and_start(dep_found);
            int retries = 0;
            while (!is_running(service_table[idx].depends_str) && retries < 20) {
                usleep(50000); retries++;
            }
        } else {
            char msg[320];
            snprintf(msg, sizeof(msg), "Dependency '%s' for '%s' not found",
                     service_table[idx].depends_str, service_table[idx].name);
            ui_warn(msg);
        }
    }

    char label[128];
    snprintf(label, sizeof(label), "Starting %s", service_table[idx].name);
    ui_task_begin(label);
    spawn_service(idx);
    ui_task_end(service_table[idx].pid > 0);
    service_table[idx].visit_state = STATE_VISITED;
}

static void ui_summary(void) {
    int running = 0;
    for (int i = 0; i < service_count; i++)
        if (service_table[i].pid > 0 && kill(service_table[i].pid, 0) == 0)
            running++;

    char host[128] = "pati";
    if (gethostname(host, sizeof(host) - 1) != 0)
        strncpy(host, "pati", sizeof(host) - 1);
    host[sizeof(host) - 1] = '\0';

    printf("\n");
    ui_box_rule();
    ui_box_line("Boot complete");
    ui_box_line("Services : %d running / %d registered", running, service_count);
    ui_box_line("Hostname : %s", host);
    ui_box_line("Console  : /dev/tty1 (fbcon)");
    ui_box_rule();
    printf("\n  %smauvyd hazır.%s\n\n", C_DIM, C_RESET);
    fflush(stdout);
    fb_refresh_once();
}

int main() {
    struct dirent **namelist;
    int n = scandir(CONFIG_DIR, &namelist, NULL, alphasort);

    pthread_t fb_thread;
    if (pthread_create(&fb_thread, NULL, fb_refresh_thread, NULL) == 0)
        pthread_detach(fb_thread);

    boot_screen();

    setup_network();

    struct sigaction sa;
    sa.sa_handler = sigchld_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;
    sigaction(SIGCHLD, &sa, NULL);

    pthread_t socket_thread;
    if (pthread_create(&socket_thread, NULL, start_control_socket, NULL) == 0)
        pthread_detach(socket_thread);

    if (n >= 0) {
        start_services(namelist, n);
        free(namelist);
    }

    if (!console_owned)
        ui_summary();
    printf("\033[?25h");
    fflush(stdout);
    fb_refresh_once();

    while (1) {
        pause();
    }
    return 0;
}