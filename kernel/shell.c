#include <ucs/shell.h>
#include <ucs/console.h>
#include <ucs/devfs.h>
#include <ucs/driver.h>
#include <ucs/net.h>
#include <ucs/virtio_net.h>
#include <ucs/kprintf.h>
#include <ucs/string.h>
#include <ucs/timer.h>
#include <ucs/cpu.h>
#include <ucs/pmm.h>
#include <ucs/vmm.h>
#include <ucs/heap.h>
#include <ucs/kernel.h>
#include <ucs/fs.h>
#include <moonshine/bootinfo.h>
#include <ucs/vga.h>
#include <ucs/user.h>
#include <ucs/klog.h>
#ifdef UCS_WITH_PKGMAN
#include <ucs/pkgman.h>
#endif

#define HAVE_ATA 1

#ifdef HAVE_ATA
#include <ucs/ata.h>
#endif

#include <stdlib.h>
#include <ctype.h>
#include <string.h>

#define SHELL_LINE_MAX 128
#define SHELL_ARG_MAX  16
#define SHELL_HISTORY_MAX 16
#define SHELL_PUSHBACK_MAX 1024

static const char shell_prompt[] = "ucs> ";

static char shell_history[SHELL_HISTORY_MAX][SHELL_LINE_MAX];
static int shell_history_count;

/* Input polled while a foreground command is running is queued here so the
 * line editor still receives it after the command returns. */
static unsigned char shell_pushback[SHELL_PUSHBACK_MAX];
static size_t shell_pushback_head;
static size_t shell_pushback_count;

static void shell_pushback_push(int c)
{
    if (shell_pushback_count >= SHELL_PUSHBACK_MAX)
        return;
    size_t tail = (shell_pushback_head + shell_pushback_count) %
                  SHELL_PUSHBACK_MAX;
    shell_pushback[tail] = (unsigned char)c;
    shell_pushback_count++;
}

static void shell_pushback_clear(void)
{
    shell_pushback_head = 0;
    shell_pushback_count = 0;
}

static int shell_getchar_nonblock(void)
{
    if (shell_pushback_count > 0) {
        int c = shell_pushback[shell_pushback_head];
        shell_pushback_head = (shell_pushback_head + 1) % SHELL_PUSHBACK_MAX;
        shell_pushback_count--;
        return c;
    }
    return console_getchar_nonblock();
}

static int shell_getchar(void)
{
    for (;;) {
        int c = shell_getchar_nonblock();
        if (c >= 0)
            return c;
        net_poll();     /* pump received network frames while idle */
        cpu_idle();
    }
}

static const char *e820_type_name(uint32_t type)
{
    switch (type) {
    case 1: return "usable";
    case 2: return "reserved";
    case 3: return "ACPI reclaim";
    case 4: return "ACPI NVS";
    case 5: return "bad RAM";
    default: return "unknown";
    }
}

static void shell_history_add(const char *line)
{
    if (!line[0])
        return;
    if (shell_history_count > 0 &&
        strcmp(shell_history[shell_history_count - 1], line) == 0)
        return;
    if (shell_history_count == SHELL_HISTORY_MAX) {
        memmove(shell_history[0], shell_history[1],
                (SHELL_HISTORY_MAX - 1) * SHELL_LINE_MAX);
        shell_history_count--;
    }
    strncpy(shell_history[shell_history_count], line, SHELL_LINE_MAX - 1);
    shell_history[shell_history_count][SHELL_LINE_MAX - 1] = '\0';
    shell_history_count++;
}

static void shell_copy_line(char *dst, size_t max, const char *src)
{
    size_t i = 0;
    while (i + 1 < max && src[i]) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static void shell_print_prompt(void)
{
    kprintf("ucs> ");
}

/* Redraw the input line using only CR, BS and spaces, so it works the same
 * on an ANSI serial terminal and the VGA text console. */
static void shell_redraw(const char *buf, size_t len, size_t cursor,
                         size_t *rendered)
{
    console_putc('\r');
    console_puts(shell_prompt);
    console_write(buf, len);

    size_t erase = *rendered > len ? *rendered - len : 0;
    for (size_t i = 0; i < erase; i++)
        console_putc(' ');

    size_t back = len + erase - cursor;
    for (size_t i = 0; i < back; i++)
        console_putc('\b');

    *rendered = len;
}

/* Wait up to ms for one input byte (used to complete an escape sequence). */
static int shell_read_timeout(uint32_t ms)
{
    uint64_t start = timer_ticks();
    uint64_t need = ((uint64_t)ms * timer_hz() + 999ULL) / 1000ULL;
    if (need == 0)
        need = 1;
    for (;;) {
        int c = shell_getchar_nonblock();
        if (c >= 0)
            return c;
        if (timer_ticks() - start >= need)
            return -1;
        cpu_idle();
    }
}

/* Poll the console for Ctrl+C while a foreground command is running. Any
 * non-Ctrl+C input is preserved for the next line-editor read. */
static bool shell_poll_interrupt(void)
{
    for (;;) {
        int c = console_getchar_nonblock();
        if (c < 0)
            return false;
        if (c == 0x03) {
            /* Flush typed-ahead input like a terminal line discipline does
             * when it delivers an interrupt. */
            shell_pushback_clear();
            return true;
        }
        shell_pushback_push(c);
    }
}

/* Wait up to ms, returning true if Ctrl+C interrupted the wait. */
static bool shell_wait_interruptible(uint32_t ms)
{
    if (ms == 0)
        return false;
    uint64_t need = ((uint64_t)ms * timer_hz() + 999ULL) / 1000ULL;
    if (need == 0)
        need = 1;
    uint64_t start = timer_ticks();
    while ((uint64_t)(timer_ticks() - start) < need) {
        if (shell_poll_interrupt()) {
            console_puts("^C\n");
            return true;
        }
        cpu_idle();
    }
    return false;
}

enum shell_key {
    SHELL_KEY_NONE = 0,
    SHELL_KEY_UP,
    SHELL_KEY_DOWN,
    SHELL_KEY_LEFT,
    SHELL_KEY_RIGHT,
    SHELL_KEY_HOME,
    SHELL_KEY_END,
    SHELL_KEY_DELETE,
};

/* Parse the remains of an ANSI/VT escape sequence (after ESC). Supports CSI
 * (ESC [) and SS3 (ESC O) cursor/editing keys as sent by terminal emulators
 * and by the PS/2 keyboard driver. */
static enum shell_key shell_read_escape(void)
{
    int c = shell_read_timeout(250);
    if (c != '[' && c != 'O')
        return SHELL_KEY_NONE;

    char params[8];
    size_t pi = 0;
    c = shell_read_timeout(250);
    while (c >= 0 && !(c >= 0x40 && c <= 0x7E)) {
        if (pi + 1 < sizeof(params))
            params[pi++] = (char)c;
        c = shell_read_timeout(250);
    }
    params[pi] = '\0';
    if (c < 0)
        return SHELL_KEY_NONE;

    switch (c) {
    case 'A': return SHELL_KEY_UP;
    case 'B': return SHELL_KEY_DOWN;
    case 'C': return SHELL_KEY_RIGHT;
    case 'D': return SHELL_KEY_LEFT;
    case 'H': return SHELL_KEY_HOME;
    case 'F': return SHELL_KEY_END;
    case '~': {
        int num = 0;
        for (size_t i = 0; i < pi; i++) {
            if (params[i] < '0' || params[i] > '9')
                break;
            num = num * 10 + (params[i] - '0');
        }
        switch (num) {
        case 1: case 7: return SHELL_KEY_HOME;
        case 3: return SHELL_KEY_DELETE;
        case 4: case 8: return SHELL_KEY_END;
        default: return SHELL_KEY_NONE;
        }
    }
    default:
        return SHELL_KEY_NONE;
    }
}

static int shell_readline(char *buf, size_t max)
{
    static bool last_cr;
    size_t len = 0;
    size_t cursor = 0;
    size_t rendered = 0;
    int hist_index = shell_history_count;
    char draft[SHELL_LINE_MAX];

    draft[0] = '\0';
    buf[0] = '\0';

    for (;;) {
        int c = shell_getchar();

        /* Swallow the LF of a CRLF sequence (serial terminals). */
        if (c == '\n' && last_cr) {
            last_cr = false;
            continue;
        }
        last_cr = false;

        if (c == '\r') {
            c = '\n';
            last_cr = true;
        }

        if (c == '\n') {
            console_putc('\n');
            buf[len] = '\0';
            return (int)len;
        }

        if (c == 0x1B) {          /* ESC: terminal escape sequence */
            switch (shell_read_escape()) {
            case SHELL_KEY_UP:
                if (hist_index > 0) {
                    if (hist_index == shell_history_count)
                        shell_copy_line(draft, sizeof(draft), buf);
                    hist_index--;
                    shell_copy_line(buf, max, shell_history[hist_index]);
                    len = strlen(buf);
                    cursor = len;
                    shell_redraw(buf, len, cursor, &rendered);
                }
                break;
            case SHELL_KEY_DOWN:
                if (hist_index < shell_history_count) {
                    hist_index++;
                    if (hist_index == shell_history_count)
                        shell_copy_line(buf, max, draft);
                    else
                        shell_copy_line(buf, max, shell_history[hist_index]);
                    len = strlen(buf);
                    cursor = len;
                    shell_redraw(buf, len, cursor, &rendered);
                }
                break;
            case SHELL_KEY_LEFT:
                if (cursor > 0) {
                    cursor--;
                    console_putc('\b');
                }
                break;
            case SHELL_KEY_RIGHT:
                if (cursor < len) {
                    console_putc(buf[cursor]);
                    cursor++;
                }
                break;
            case SHELL_KEY_HOME:
                while (cursor > 0) {
                    cursor--;
                    console_putc('\b');
                }
                break;
            case SHELL_KEY_END:
                while (cursor < len) {
                    console_putc(buf[cursor]);
                    cursor++;
                }
                break;
            case SHELL_KEY_DELETE:
                if (cursor < len) {
                    memmove(buf + cursor, buf + cursor + 1, len - cursor - 1);
                    len--;
                    shell_redraw(buf, len, cursor, &rendered);
                }
                break;
            default:
                break;
            }
            continue;
        }

        if (c == '\b' || c == 0x7F) {   /* backspace / delete */
            if (cursor > 0) {
                memmove(buf + cursor - 1, buf + cursor, len - cursor);
                cursor--;
                len--;
                shell_redraw(buf, len, cursor, &rendered);
            }
            continue;
        }

        if (c == 0x03) {          /* Ctrl+C: cancel line */
            console_puts("^C\n");
            buf[0] = '\0';
            return -1;
        }

        if (c == 0x0C) {          /* Ctrl+L: clear screen, redraw line */
            console_clear();
            console_puts(shell_prompt);
            console_write(buf, len);
            rendered = len;
            for (size_t i = cursor; i < len; i++)
                console_putc('\b');
            continue;
        }

        if (c == 0x01) {          /* Ctrl+A: start of line */
            while (cursor > 0) {
                cursor--;
                console_putc('\b');
            }
            continue;
        }

        if (c == 0x05) {          /* Ctrl+E: end of line */
            while (cursor < len) {
                console_putc(buf[cursor]);
                cursor++;
            }
            continue;
        }

        if (c == 0x0B) {          /* Ctrl+K: kill to end of line */
            len = cursor;
            shell_redraw(buf, len, cursor, &rendered);
            continue;
        }

        if (c == 0x15) {          /* Ctrl+U: kill whole line */
            len = 0;
            cursor = 0;
            shell_redraw(buf, len, cursor, &rendered);
            continue;
        }

        if (c == 0x17) {          /* Ctrl+W: delete previous word */
            size_t start = cursor;
            while (start > 0 && buf[start - 1] == ' ')
                start--;
            while (start > 0 && buf[start - 1] != ' ')
                start--;
            if (start < cursor) {
                memmove(buf + start, buf + cursor, len - cursor);
                len -= cursor - start;
                cursor = start;
                shell_redraw(buf, len, cursor, &rendered);
            }
            continue;
        }

        if (c < 0x20 || c >= 0x7F)
            continue;

        if (len + 1 >= max) {
            console_putc('\a');
            continue;
        }

        if (cursor == len) {
            buf[len++] = (char)c;
            cursor++;
            console_putc((char)c);
            rendered = len;
        } else {
            memmove(buf + cursor + 1, buf + cursor, len - cursor);
            buf[cursor++] = (char)c;
            len++;
            shell_redraw(buf, len, cursor, &rendered);
        }
    }
}

static int shell_tokenize(char *line, char **argv, int max_args)
{
    int argc = 0;
    char *p = line;

    while (*p) {
        while (*p == ' ' || *p == '\t')
            *p++ = '\0';
        if (!*p || argc >= max_args)
            break;

        if (*p == '"') {
            p++;
            argv[argc++] = p;
            while (*p && *p != '"')
                p++;
            if (*p == '"')
                *p++ = '\0';
        } else {
            argv[argc++] = p;
            while (*p && *p != ' ' && *p != '\t')
                p++;
            if (*p)
                *p++ = '\0';
        }
    }
    return argc;
}

/* Unix-style environment variable support */
#define ENV_VAR_MAX 32
#define ENV_VAL_LEN 64
static char env_vars[ENV_VAR_MAX][ENV_VAL_LEN + 8];
static int env_count;

static void env_unset(const char *key);

static int env_get(const char *key, char *value, size_t size)
{
    for (int i = 0; i < env_count; i++) {
        const char *eq = strchr(env_vars[i], '=');
        if (eq && strncmp(key, env_vars[i], (size_t)(eq - env_vars[i])) == 0) {
            const char *val = eq + 1;
            size_t len = strlen(val);
            if (len < size) {
                memcpy(value, val, len + 1);
                return 0;
            }
        }
    }
    return -1;
}

static int env_set(const char *key, const char *value)
{
    if (!key || !value) return -1;
    env_unset(key);
    if (env_count >= ENV_VAR_MAX) return -1;
    size_t klen = strlen(key);
    if (klen > ENV_VAL_LEN - 1) klen = ENV_VAL_LEN - 1;
    memcpy(env_vars[env_count], key, klen);
    env_vars[env_count][klen] = '=';
    size_t vlen = strlen(value);
    if (vlen > ENV_VAL_LEN - klen - 1) vlen = ENV_VAL_LEN - klen - 1;
    memcpy(env_vars[env_count] + klen + 1, value, vlen);
    env_vars[env_count][sizeof(env_vars[env_count]) - 1] = '\0';
    return env_count++;
}

static void env_unset(const char *key)
{
    for (int i = 0; i < env_count; i++) {
        const char *eq = strchr(env_vars[i], '=');
        size_t keylen = eq ? (size_t)(eq - env_vars[i]) : strlen(env_vars[i]);
        if (strlen(key) == keylen && strncmp(key, env_vars[i], keylen) == 0) {
            for (int j = i; j < env_count - 1; j++)
                strcpy(env_vars[j], env_vars[j + 1]);
            env_count--;
            env_vars[env_count][0] = '\0';
            return;
        }
    }
}

static void env_print(void)
{
    for (int i = 0; i < env_count; i++)
        kprintf("%s\n", env_vars[i]);
}

/* Unix-style builtins */
static int cmd_true(int argc, char **argv) { kprintf("true\n"); return 0; }
static int cmd_false(int argc, char **argv) { kprintf("false\n"); return 1; }
static int cmd_exit(int argc, char **argv)
{
    kprintf("exit\n");
    cpu_debug_exit(0);
    return 0;
}
static int cmd_env(int argc, char **argv)
{
    if (argc > 1) {
        const char *arg = argv[1];
        const char *eq = strchr(arg, '=');
        if (eq) env_set(arg, eq + 1);
        else kprintf("env: invalid assignment '%s'\n", arg);
    } else {
        env_print();
    }
    return 0;
}
static int cmd_set(int argc, char **argv)
{
    /* Unix-style: set VAR VALUE, or set VAR=VALUE */
    if (argc == 1) { env_print(); return 0; }
    if (argc >= 3) { env_set(argv[1], argv[2]); return 0; }
    const char *arg = argv[1];
    const char *eq = strchr(arg, '=');
    if (eq) { env_set(arg, eq + 1); return 0; }
    kprintf("set: invalid assignment '%s'\n", arg);
    return 1;
}
static int cmd_unset(int argc, char **argv)
{
    if (argc < 2) { kprintf("unset: missing operand\n"); return 1; }
    env_unset(argv[1]);
    return 0;
}
static int cmd_type(int argc, char **argv)
{
    if (argc < 2) { kprintf("type: missing operand\n"); return 1; }
    const char *cmd = argv[1];
    /* Builtins. */
    if (strcmp(cmd, "true") == 0 || strcmp(cmd, "false") == 0 ||
        strcmp(cmd, "exit") == 0 || strcmp(cmd, "env") == 0 ||
        strcmp(cmd, "set") == 0 || strcmp(cmd, "unset") == 0 ||
        strcmp(cmd, "type") == 0 || strcmp(cmd, "which") == 0 ||
        strcmp(cmd, "source") == 0 || strcmp(cmd, "whoami") == 0 ||
        strcmp(cmd, "date") == 0 || strcmp(cmd, "info") == 0 ||
        strcmp(cmd, "mem") == 0 || strcmp(cmd, "map") == 0 ||
        strcmp(cmd, "cpu") == 0 || strcmp(cmd, "uptime") == 0 ||
        strcmp(cmd, "ticks") == 0 || strcmp(cmd, "echo") == 0 ||
        strcmp(cmd, "sleep") == 0 || strcmp(cmd, "heaptest") == 0 ||
        strcmp(cmd, "runuser") == 0 || strcmp(cmd, "history") == 0 ||
        strcmp(cmd, "clear") == 0 || strcmp(cmd, "version") == 0 ||
        strcmp(cmd, "reboot") == 0 || strcmp(cmd, "halt") == 0 ||
        strcmp(cmd, "poweroff") == 0 || strcmp(cmd, "quit") == 0 ||
        strcmp(cmd, "pwd") == 0 || strcmp(cmd, "ls") == 0 ||
        strcmp(cmd, "cat") == 0 || strcmp(cmd, "cd") == 0 ||
        strcmp(cmd, "hostname") == 0 || strcmp(cmd, "stty") == 0 ||
        strcmp(cmd, "dev") == 0 || strcmp(cmd, "ifconfig") == 0 ||
        strcmp(cmd, "ping") == 0 || strcmp(cmd, "udp") == 0) {
        kprintf("%s: shell builtin\n", cmd);
        return 0;
    }
    /* External command in /bin. */
    if (fs_lookup(cmd) == 0) {
        char path[SHELL_LINE_MAX + 8];
        ksnprintf(path, sizeof(path), "/bin/%s", cmd);
        if (fs_lookup(path) == 0) {
            kprintf("%s: /bin/%s\n", cmd, cmd);
            return 0;
        }
    }
    kprintf("%s: not found\n", cmd);
    return 1;
}
static int cmd_which(int argc, char **argv)
{
    if (argc < 2) { kprintf("which: missing operand\n"); return 1; }
    const char *cmd = argv[1];
    /* Check for builtins first */
    if (strcmp(cmd, "true") == 0 || strcmp(cmd, "false") == 0 ||
        strcmp(cmd, "exit") == 0 || strcmp(cmd, "env") == 0 ||
        strcmp(cmd, "set") == 0 || strcmp(cmd, "unset") == 0 ||
        strcmp(cmd, "type") == 0 || strcmp(cmd, "which") == 0 ||
        strcmp(cmd, "source") == 0 || strcmp(cmd, "whoami") == 0 ||
        strcmp(cmd, "date") == 0 || strcmp(cmd, "info") == 0 ||
        strcmp(cmd, "mem") == 0 || strcmp(cmd, "map") == 0 ||
        strcmp(cmd, "cpu") == 0 || strcmp(cmd, "uptime") == 0 ||
        strcmp(cmd, "ticks") == 0 || strcmp(cmd, "echo") == 0 ||
        strcmp(cmd, "sleep") == 0 || strcmp(cmd, "heaptest") == 0 ||
        strcmp(cmd, "runuser") == 0 || strcmp(cmd, "history") == 0 ||
        strcmp(cmd, "clear") == 0 || strcmp(cmd, "version") == 0 ||
        strcmp(cmd, "reboot") == 0 || strcmp(cmd, "halt") == 0 ||
        strcmp(cmd, "poweroff") == 0 || strcmp(cmd, "quit") == 0 ||
        strcmp(cmd, "pwd") == 0 || strcmp(cmd, "ls") == 0 ||
        strcmp(cmd, "cat") == 0 || strcmp(cmd, "cd") == 0 ||
        strcmp(cmd, "hostname") == 0 || strcmp(cmd, "stty") == 0 ||
        strcmp(cmd, "dev") == 0 || strcmp(cmd, "ifconfig") == 0 ||
        strcmp(cmd, "ping") == 0 || strcmp(cmd, "udp") == 0) {
        kprintf("%s: shell builtin\n", cmd);
        return 0;
    }
    /* External command in /bin. */
    char path[SHELL_LINE_MAX + 8];
    ksnprintf(path, sizeof(path), "/bin/%s", cmd);
    if (fs_lookup(path) == 0) {
        kprintf("/bin/%s\n", cmd);
        return 0;
    }
    kprintf("%s: not found\n", cmd);
    return 1;
}
static int cmd_whoami(void) { kprintf("ucs\n"); return 0; }
static int cmd_date(int argc, char **argv) { kprintf("unix-time unsupported\n"); return 1; }

/* Callback printed once per registered driver by driver_foreach. */
static void cmd_dev_list_one(struct driver *drv, void *arg)
{
    (void)arg;
    kprintf("  %-7s %s    %s\n", drv->name,
            (drv->ops && drv->ops->read) ? "yes" : "no",
            (drv->ops && drv->ops->write) ? "yes" : "no");
}

/* List registered device drivers, or write text to one.
 *
 *   dev                 list all registered drivers
 *   dev write <name> <text>   write <text> to the named driver (e.g. com1)
 */
static void cmd_dev(int argc, char **argv)
{
    if (argc < 2) {
        int n = driver_count();
        kprintf("Registered drivers (%d):\n", n);
        if (n == 0) {
            kprintf("  (none)\n");
            return;
        }
        kprintf("  NAME    READ WRITE\n");
        driver_foreach(cmd_dev_list_one, NULL);
        return;
    }

    if (strcmp(argv[1], "write") == 0) {
        if (argc < 4) {
            kprintf("dev: usage: dev write <name> <text>\n");
            return;
        }
        struct driver *drv = driver_lookup(argv[2]);
        if (!drv) {
            kprintf("dev: %s: no such driver\n", argv[2]);
            return;
        }
        if (!drv->ops || !drv->ops->write) {
            kprintf("dev: %s: write not supported\n", argv[2]);
            return;
        }
        /* Join remaining arguments into a single string separated by spaces. */
        size_t len = 0;
        for (int i = 3; i < argc; i++)
            len += strlen(argv[i]) + (i > 3 ? 1 : 0);
        char *buf = kmalloc(len + 1);
        if (!buf) {
            kprintf("dev: out of memory\n");
            return;
        }
        size_t pos = 0;
        for (int i = 3; i < argc; i++) {
            if (i > 3)
                buf[pos++] = ' ';
            size_t sl = strlen(argv[i]);
            memcpy(buf + pos, argv[i], sl);
            pos += sl;
        }
        buf[pos] = '\0';
        int n = driver_write(argv[2], buf, pos);
        kfree(buf);
        if (n < 0)
            kprintf("dev: write to %s failed (%d)\n", argv[2], n);
        else
            kprintf("dev: wrote %d bytes to %s\n", n, argv[2]);
        return;
    }

    kprintf("dev: unknown operand '%s' (try 'dev' or 'dev write <name> <text>')\n",
            argv[1]);
}

/* Report the active terminal size: "rows columns". Derived from the framebuffer
 * text grid when a VBE framebuffer is active, otherwise the fixed VGA 80x25. */
static void cmd_stty(int argc, char **argv)
{
    if (argc < 2) {
        kprintf("stty: missing operand (try 'stty size')\n");
        return;
    }
    if (strcmp(argv[1], "size") == 0) {
        kprintf("%d %d\n", console_rows(), console_columns());
        return;
    }
    kprintf("stty: unsupported option '%s' (try 'stty size')\n", argv[1]);
}

/* Parse a non-negative decimal integer; returns -1 if not a number. */
static int shell_parse_uint(const char *s)
{
    int v = 0;
    int got = 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9')
            return -1;
        v = v * 10 + (*s - '0');
        got = 1;
    }
    return got ? v : -1;
}

static void cmd_ifconfig(int argc, char **argv)
{
    char ip[16];
    (void)argc; (void)argv;
    if (!virtio_net_present()) {
        kprintf("ifconfig: no network interface\n");
        return;
    }
    ipv4_ntoa(net_ip_addr, ip, sizeof(ip));
    kprintf("eth0:    HWaddr %02x:%02x:%02x:%02x:%02x:%02x\n",
            net_hw_addr[0], net_hw_addr[1], net_hw_addr[2],
            net_hw_addr[3], net_hw_addr[4], net_hw_addr[5]);
    kprintf("          inet addr:%s  Bcast:%u.%u.%u.%u  Mask:%u.%u.%u.%u\n",
            ip,
            net_ip_broadcast[0], net_ip_broadcast[1],
            net_ip_broadcast[2], net_ip_broadcast[3],
            net_ip_netmask[0], net_ip_netmask[1],
            net_ip_netmask[2], net_ip_netmask[3]);
    char gw[16];
    ipv4_ntoa(net_ip_gateway, gw, sizeof(gw));
    kprintf("          gateway:%s\n", gw);
}

static void cmd_ping(int argc, char **argv)
{
    if (argc < 2) {
        kprintf("ping: missing host operand\n");
        return;
    }
    uint8_t ip[4];
    if (!ipv4_aton(argv[1], ip)) {
        kprintf("ping: bad address '%s'\n", argv[1]);
        return;
    }
    int count = (argc >= 3) ? shell_parse_uint(argv[2]) : 1;
    if (count < 1) count = 1;
    int sent = 0, recv = 0;
    for (int i = 0; i < count; i++) {
        if (net_ping(ip) == 0)
            recv++;
        sent++;
    }
    kprintf("net: %d packets transmitted, %d received, %d%% loss\n",
            sent, recv, count ? (100 * (sent - recv) / count) : 0);
}

static void cmd_udp(int argc, char **argv)
{
    if (argc < 2) {
        kprintf("udp: usage: udp bind <port> | send <ip> <port> <data> | recv <port> | list\n");
        return;
    }
    if (strcmp(argv[1], "list") == 0) {
        kprintf("UDP sockets:\n");
        net_udp_list();
        return;
    }
    if (strcmp(argv[1], "bind") == 0) {
        if (argc < 3) { kprintf("udp bind: missing port\n"); return; }
        int port = shell_parse_uint(argv[2]);
        if (port < 1 || port > 65535) { kprintf("udp bind: invalid port\n"); return; }
        int sock = net_udp_bind(port);
        if (sock >= 0)
            kprintf("udp: bound sock=%d port=%d\n", sock, port);
        else
            kprintf("udp bind: failed (port in use or no sockets available)\n");
        return;
    }
    if (strcmp(argv[1], "send") == 0) {
        if (argc < 5) { kprintf("udp send: usage: udp send <ip> <port> <data>\n"); return; }
        uint8_t ip[4];
        if (!ipv4_aton(argv[2], ip)) { kprintf("udp send: bad IP\n"); return; }
        int port = shell_parse_uint(argv[3]);
        if (port < 1 || port > 65535) { kprintf("udp send: invalid port\n"); return; }
        if (net_udp_sendto(ip, port, argv[4], strlen(argv[4])) == 0)
            kprintf("udp: sent %zu bytes to %u.%u.%u.%u:%d\n",
                    strlen(argv[4]), ip[0], ip[1], ip[2], ip[3], port);
        else
            kprintf("udp send: failed\n");
        return;
    }
    if (strcmp(argv[1], "recv") == 0) {
        if (argc < 3) { kprintf("udp recv: missing port\n"); return; }
        int port = shell_parse_uint(argv[2]);
        if (port < 1 || port > 65535) { kprintf("udp recv: invalid port\n"); return; }
        int sock = net_udp_socket(port);
        if (sock < 0) { kprintf("udp recv: no socket bound to port %d\n", port); return; }
        uint8_t src_ip[4];
        uint16_t src_port;
        char buf[256];
        int n = net_udp_recv(sock, buf, sizeof(buf), src_ip, &src_port);
        if (n >= 0) {
            buf[n] = '\0';
            kprintf("udp: recv %d bytes from %u.%u.%u.%u:%u: %s\n",
                    n, src_ip[0], src_ip[1], src_ip[2], src_ip[3], src_port, buf);
        } else {
            kprintf("udp recv: no data queued\n");
        }
        return;
    }
    kprintf("udp: unknown subcommand '%s'\n", argv[1]);
}

static int cmd_dmesg(void) { klog_dump(); return 0; }
static void shell_execute(char *line);

static int cmd_source(int argc, char **argv)
{
    if (argc < 2) { kprintf("source: missing filename\n"); return 1; }
    void *data = NULL;
    size_t size = 0;
    if (fs_read_file(argv[1], &data, &size) != 0 || !data) {
        kprintf("source: cannot open %s\n", argv[1]);
        return 1;
    }
    char line[SHELL_LINE_MAX];
    size_t pos = 0;
    while (pos < size) {
        size_t i = 0;
        while (pos < size) {
            char c = ((char *)data)[pos];
            pos++;
            if (c == '\n' || c == '\r')
                break;
            if (i < SHELL_LINE_MAX - 1)
                line[i++] = c;
        }
        line[i] = '\0';
        if (line[0] == '\0' || line[0] == '#')
            continue;
        shell_execute(line);
    }
    kfree(data);
    return 0;
}

static void cmd_cat(const char *path)
{
    if (!path || !path[0]) {
        kprintf("cat: missing file operand\n");
        return;
    }
    if (devfs_is_dev_path(path)) {
        const char *name = devfs_device_name(path);
        char buf[256];
        if (!name) {
            /* /dev itself: list it */
            devfs_list();
            return;
        }
        int total = 0;
        for (;;) {
            int n = devfs_read(name, buf, sizeof(buf));
            if (n <= 0)
                break;
            for (int i = 0; i < n; i++) {
                if (buf[i] == '\0')
                    continue;
                console_putc((char)buf[i]);
            }
            total += n;
            if (n < (int)sizeof(buf))
                break;
        }
        console_putc('\n');
        if (total < 0)
            kprintf("cat: %s: read error\n", path);
        return;
    }
    if (fs_cat(path) != 0) {
        kprintf("cat: %s: no such file\n", path);
    }
}

static void cmd_help(void)
{
    kprintf("UCShell - BusyBox-like utilities for UCS\n");
    kprintf("Project: %s\n", UCS_CREDIT);
    kprintf("UCS shell commands:\n");
    kprintf("Commands:\n");
    kprintf("  help        show this help\n");
    kprintf("  info        kernel, boot, CPU and memory summary\n");
    kprintf("  mem         physical memory and heap statistics\n");
    kprintf("  map         print the E820 memory map\n");
    kprintf("  cpu         CPU vendor/brand/features\n");
    kprintf("  uptime      time since boot (ms, ticks)\n");
    kprintf("  ticks       timer tick count\n");
    kprintf("  echo ...    print arguments\n");
    kprintf("  sleep <ms>  busy-wait using the timer interrupt\n");
    kprintf("  heaptest    exercise kmalloc/kfree\n");
    kprintf("  runuser     run the embedded ring-3 user program\n");
    kprintf("  history     show command history\n");
    kprintf("  clear       clear the terminal (VGA + ANSI serial)\n");
    kprintf("  version     print kernel version\n");
    kprintf("  cat <file>  print file contents\n");
    kprintf("  pwd         print current directory\n");
    kprintf("  ls          list directory contents\n");
    kprintf("  cd <path>   change current directory\n");
    kprintf("  hostname    show or set hostname\n");
    kprintf("  env         print environment or set VAR=VALUE\n");
    kprintf("  set <var> <value>  set an environment variable\n");
    kprintf("  unset <var> clear an environment variable\n");
    kprintf("  stty size   print the active terminal size (rows columns)\n");
    kprintf("  dev         list registered device drivers\n");
    kprintf("  dev write <name> <text>  write text to a device driver\n");
    kprintf("  ifconfig    show network interface configuration\n");
    kprintf("  ping <ip> [count]  send ICMP echo requests\n");
    kprintf("  udp list|bind <port>|send <ip> <port> <data>|recv <port>\n");
    kprintf("  type <cmd>  show how a command resolves\n");
    kprintf("  which <cmd> locate a command (builtin or /bin)\n");
    kprintf("  source <file>       run a script of shell commands\n");
    kprintf("  whoami      print current user\n");
    kprintf("  <command>   run executable /bin/<command>\n");
#ifdef UCS_WITH_PKGMAN
    kprintf("  pkgman ...  package manager (install, remove, load, list, help)\n");
#endif
    kprintf("  ata read    read disk sectors (LBA and count)\n");
    kprintf("  cat <file>  print file contents\n");
    kprintf("  reboot      reboot the machine\n");
    kprintf("  halt        stop the CPU\n");
    kprintf("  poweroff    attempt ACPI power-off\n");
    kprintf("  quit        exit QEMU via isa-debug-exit\n");
}

static void cmd_info(void)
{
    const struct moonshine_bootinfo *bi = kernel_bootinfo();
    const struct cpu_info *cpu = cpu_get_info();
    struct pmm_stats ps;
    struct heap_stats hs;
    pmm_get_stats(&ps);
    heap_get_stats(&hs);

    kprintf("Kernel:   %s (%s, built %s %s)\n", UCS_NAME, UCS_VERSION, __DATE__, __TIME__);
    kprintf("Project:  %s\n", UCS_CREDIT);
    kprintf("Arch:     x86_64 (long mode, 4-level paging)\n");
    kprintf("Boot:     Moonshine, drive=0x%x, E820 entries=%u\n",
            bi->boot_drive, bi->e820_count);
    kprintf("Kernel:   phys=%p size=%lu bytes\n",
            (void *)(uintptr_t)bi->kernel_phys, bi->kernel_size);
    kprintf("CPU:      %s %s\n", cpu->vendor, cpu->brand);
    kprintf("Paging:   kernel PML4=%p\n",
            (void *)(uintptr_t)vmm_kernel_pml4());
    kprintf("Memory:   usable=%lu MiB, free=%lu MiB, heap used=%lu KiB / %lu KiB\n",
            ps.usable_bytes >> 20, ps.free_bytes >> 20,
            hs.used_bytes >> 10, hs.mapped_bytes >> 10);
    kprintf("Uptime:   %lu ms, %lu ticks @ %u Hz\n",
            timer_uptime_ms(), timer_ticks(), timer_hz());
}

static void cmd_mem(void)
{
    struct pmm_stats ps;
    struct heap_stats hs;
    pmm_get_stats(&ps);
    heap_get_stats(&hs);

    kprintf("Physical memory manager:\n");
    kprintf("  usable:      %lu bytes (%lu MiB)\n", ps.usable_bytes, ps.usable_bytes >> 20);
    kprintf("  used:        %lu bytes (%lu MiB)\n", ps.used_bytes, ps.used_bytes >> 20);
    kprintf("  free:        %lu bytes (%lu MiB)\n", ps.free_bytes, ps.free_bytes >> 20);
    kprintf("  free frames: %lu of %lu (4 KiB each)\n", ps.free_frames, ps.total_frames);
    kprintf("Kernel heap:\n");
    kprintf("  virtual:     %p .. %p\n", (void *)(uintptr_t)VMM_HEAP_BASE,
            (void *)(uintptr_t)VMM_HEAP_LIMIT);
    kprintf("  mapped:      %lu bytes (%lu KiB)\n", hs.mapped_bytes, hs.mapped_bytes >> 10);
    kprintf("  used:        %lu bytes (%lu KiB)\n", hs.used_bytes, hs.used_bytes >> 10);
    kprintf("  free:        %lu bytes (%lu KiB)\n", hs.free_bytes, hs.free_bytes >> 10);
    kprintf("  blocks:      %lu\n", hs.blocks);
}

static void cmd_map(void)
{
    const struct moonshine_bootinfo *bi = kernel_bootinfo();
    uint32_t count = bi->e820_count;
    if (count > MOONSHINE_E820_MAX)
        count = MOONSHINE_E820_MAX;

    kprintf("E820 memory map (%u entries):\n", count);
    kprintf("  base               length             type\n");
    for (uint32_t i = 0; i < count; i++) {
        const struct moonshine_e820_entry *e = &bi->e820[i];
        kprintf("  %p  %p  %u (%s)\n",
                (void *)(uintptr_t)e->base, (void *)(uintptr_t)e->length,
                e->type, e820_type_name(e->type));
    }
}

static void cmd_cpu(void)
{
    const struct cpu_info *cpu = cpu_get_info();
    kprintf("Vendor: %s\n", cpu->vendor);
    kprintf("Brand:  %s\n", cpu->brand);
    kprintf("Leaves: basic max=0x%x, extended max=0x%x\n",
            cpu->max_basic_leaf, cpu->max_ext_leaf);
    kprintf("Feat 1: ecx=0x%08x edx=0x%08x\n",
            cpu->features_ecx, cpu->features_edx);
    kprintf("  SSE3=%d PCLMUL=%d SSSE3=%d SSE4.1=%d SSE4.2=%d AVX=%d\n",
            (cpu->features_ecx >> 0) & 1, (cpu->features_ecx >> 1) & 1,
            (cpu->features_ecx >> 9) & 1, (cpu->features_ecx >> 19) & 1,
            (cpu->features_ecx >> 20) & 1, (cpu->features_ecx >> 28) & 1);
    kprintf("  FPU=%d TSC=%d APIC=%d SSE=%d SSE2=%d\n",
            (cpu->features_edx >> 0) & 1, (cpu->features_edx >> 4) & 1,
            (cpu->features_edx >> 9) & 1, (cpu->features_edx >> 25) & 1,
            (cpu->features_edx >> 26) & 1);
    kprintf("Feat ext: edx=0x%08x\n", cpu->ext_features_edx);
    kprintf("  SYSCALL=%d NX=%d LM=%d\n",
            (cpu->ext_features_edx >> 11) & 1,
            (cpu->ext_features_edx >> 20) & 1,
            (cpu->ext_features_edx >> 29) & 1);
}

static void cmd_heaptest(void)
{
    const size_t a_size = 100, b_size = 4096, c_size = 33;
    unsigned char *a = kmalloc(a_size);
    unsigned char *b = kmalloc(b_size);
    unsigned char *c = kmalloc(c_size);
    struct heap_stats hs;

    if (!a || !b || !c) {
        kprintf("heaptest: allocation failed (a=%p b=%p c=%p)\n", a, b, c);
        kfree(a);
        kfree(b);
        kfree(c);
        return;
    }

    memset(a, 0xAA, a_size);
    memset(b, 0x55, b_size);
    memset(c, 0xCC, c_size);

    bool ok = true;
    for (size_t i = 0; i < a_size; i++)
        if (a[i] != 0xAA) ok = false;
    for (size_t i = 0; i < b_size; i++)
        if (b[i] != 0x55) ok = false;
    for (size_t i = 0; i < c_size; i++)
        if (c[i] != 0xCC) ok = false;

    heap_get_stats(&hs);
    kprintf("heaptest: a=%p(%lu) b=%p(%lu) c=%p(%lu) pattern=%s\n",
            (void *)a, (unsigned long)a_size, (void *)b, (unsigned long)b_size,
            (void *)c, (unsigned long)c_size, ok ? "ok" : "FAILED");
    kprintf("heaptest: heap used=%lu bytes, free=%lu bytes, blocks=%lu\n",
            hs.used_bytes, hs.free_bytes, hs.blocks);

    kfree(b);
    kfree(a);
    kfree(c);

    heap_get_stats(&hs);
    kprintf("heaptest: after free used=%lu bytes, free=%lu bytes, blocks=%lu\n",
            hs.used_bytes, hs.free_bytes, hs.blocks);
}

static void cmd_ata_read(const char *arg)
{
    if (!arg || !arg[0]) {
        kprintf("ata read: missing arguments\n");
        kprintf("usage: ata read <lba> <sectors>\n");
        return;
    }
    
    // Parse "<lba> <sectors>" as two whitespace-separated integers.
    uint32_t lba = 0;
    uint32_t sectors = 0;
    char *p = (char *)arg;
    int digits = 0;
    while (*p && *p != ' ') {
        if (*p >= '0' && *p <= '9') {
            lba = lba * 10 + (*p - '0');
            digits++;
        }
        p++;
    }
    if (*p != ' ' || digits == 0) {
        kprintf("invalid lba: %s\n", arg);
        return;
    }
    
    char *next = p + 1;
    while (*next) {
        if (*next >= '0' && *next <= '9') {
            sectors = sectors * 10 + (*next - '0');
            digits++;
        }
        next++;
    }
    if (digits == 0) {
        kprintf("invalid sectors: %s\n", arg);
        return;
    }
    
    uint8_t buffer[512 * 16];  // 16 sectors = 8KB buffer
    
    if (ata_read(lba, sectors, buffer) != true) {
        kprintf("ata read failed\n");
        return;
    }
    
    kprintf("Read %u sectors from LBA %u: ", sectors, lba);
    for (uint32_t i = 0; i < sectors; i++) {
        kprintf("  LBA %u: ", lba + i);
        for (int j = 0; j < 16; j++) {
            kprintf("%02x ", buffer[i * 16 + j]);
        }
        kprintf("\n");
    }
    kprintf("Read complete.\n");
}

static void cmd_hostname(const char *arg)
{
    if (!arg || !arg[0]) {
        kprintf("hostname: %s\n", kernel_hostname());
        return;
    }
    if (kernel_set_hostname(arg) != 0) {
        kprintf("hostname: name too long (max 63 chars)\n");
        return;
    }
    kprintf("hostname set to %s\n", kernel_hostname());
}

static void cmd_history(void)
{
    for (int i = 0; i < shell_history_count; i++)
        kprintf("%3d  %s\n", i + 1, shell_history[i]);
}

static void cmd_pwd(void)
{
    kprintf("current directory: %s\n", fs_cwd());
}

static void cmd_ls(const char *path)
{
    if (devfs_is_dev_path(path ? path : "")) {
        devfs_list();
        return;
    }
    fs_list_dir(path);   /* NULL path lists the current directory */
}

static void cmd_cd(const char *path)
{
    if (!path) {
        kprintf("cd: missing directory\n");
        return;
    }
    if (fs_cd(path) != 0) {
        kprintf("cd: %s: no such directory\n", path);
    }
}

static void shell_run_external(int argc, char **argv)
{
    const char *cmd = argv[0];
    bool explicit_path = strchr(cmd, '/') != NULL;
    char path[SHELL_LINE_MAX + 8];
    size_t prefix_len = explicit_path ? 0 : 5; /* "/bin/" */
    size_t cmd_len = strlen(cmd);

    if (prefix_len + cmd_len >= sizeof(path)) {
        kprintf("exec: %s: path too long\n", cmd);
        return;
    }
    if (!explicit_path)
        memcpy(path, "/bin/", prefix_len);
    memcpy(path + prefix_len, cmd, cmd_len + 1);

    if (devfs_is_dev_path(path)) {
        kprintf("exec: %s: cannot execute a device\n", cmd);
        return;
    }
    if (fs_lookup(path) != 0) {
        if (explicit_path)
            kprintf("exec: %s: no such file\n", cmd);
        else
            kprintf("unknown command: %s (type 'help')\n", cmd);
        return;
    }

    (void)user_exec_path(path, argc, argv);
}

static void shell_execute(char *line)
{
    char *argv[SHELL_ARG_MAX];
    int argc = shell_tokenize(line, argv, SHELL_ARG_MAX);
    if (argc == 0)
        return;

    const char *cmd = argv[0];

    if (strcmp(cmd, "help") == 0) {
        cmd_help();
    } else if (strcmp(cmd, "info") == 0) {
        cmd_info();
    } else if (strcmp(cmd, "mem") == 0) {
        cmd_mem();
    } else if (strcmp(cmd, "map") == 0) {
        cmd_map();
    } else if (strcmp(cmd, "cpu") == 0) {
        cmd_cpu();
    } else if (strcmp(cmd, "uptime") == 0) {
        kprintf("uptime: %lu ms, %lu ticks\n", timer_uptime_ms(), timer_ticks());
    } else if (strcmp(cmd, "ticks") == 0) {
        kprintf("ticks: %lu\n", timer_ticks());
    } else if (strcmp(cmd, "echo") == 0) {
        for (int i = 1; i < argc; i++) {
            if (i > 1)
                console_putc(' ');
            const char *arg = argv[i];
            /* Expand $VAR environment references */
            if (arg[0] == '$' && arg[1] != '\0') {
                char val[ENV_VAL_LEN + 8];
                if (env_get(arg + 1, val, sizeof(val)) == 0)
                    console_puts(val);
                /* unknown variable expands to nothing */
            } else {
                console_puts(arg);
            }
        }
        console_putc('\n');
    } else if (strcmp(cmd, "sleep") == 0) {
        uint64_t ms;
        if (argc < 2 || parse_u64(argv[1], &ms) != 0) {
            kprintf("usage: sleep <milliseconds>\n");
        } else {
            kprintf("sleeping %lu ms...\n", ms);
            if (!shell_wait_interruptible((uint32_t)ms))
                kprintf("awake\n");
        }
    } else if (strcmp(cmd, "heaptest") == 0) {
        cmd_heaptest();
    } else if (strcmp(cmd, "runuser") == 0) {
        int rc = user_run_embedded_hello();
        if (rc >= 0)
            kprintf("user: exit(%d)\n", rc);
        kprintf("runuser: returned %d\n", rc);
    } else if (strcmp(cmd, "history") == 0) {
        cmd_history();
    } else if (strcmp(cmd, "clear") == 0) {
        console_clear();
    } else if (strcmp(cmd, "version") == 0) {
        kprintf("%s %s (x86_64, %s, built %s %s)\n",
                UCS_NAME, UCS_VERSION, UCS_CREDIT, __DATE__, __TIME__);
    } else if (strcmp(cmd, "reboot") == 0) {
        kprintf("rebooting...\n");
        cpu_reboot();
    } else if (strcmp(cmd, "halt") == 0) {
        kprintf("halting CPU\n");
        cpu_halt_forever();
    } else if (strcmp(cmd, "poweroff") == 0) {
        kprintf("powering off...\n");
        cpu_poweroff();
    } else if (strcmp(cmd, "quit") == 0) {
        kprintf("quit: requesting debug exit\n");
        cpu_debug_exit(0);
        cpu_poweroff();
    } else if (strcmp(cmd, "pwd") == 0) {
        cmd_pwd();
    } else if (strcmp(cmd, "ls") == 0) {
        cmd_ls(argc > 1 ? argv[1] : NULL);
    } else if (strcmp(cmd, "cat") == 0) {
        cmd_cat(argc > 1 ? argv[1] : NULL);
    } else if (strcmp(cmd, "cd") == 0) {
        cmd_cd(argc > 1 ? argv[1] : NULL);
    } else if (strcmp(cmd, "hostname") == 0) {
        cmd_hostname(argc > 1 ? argv[1] : NULL);
    } else if (strcmp(cmd, "env") == 0) {
        cmd_env(argc, argv);
    } else if (strcmp(cmd, "set") == 0) {
        cmd_set(argc, argv);
    } else if (strcmp(cmd, "unset") == 0) {
        cmd_unset(argc, argv);
    } else if (strcmp(cmd, "type") == 0) {
        cmd_type(argc, argv);
    } else if (strcmp(cmd, "which") == 0) {
        cmd_which(argc, argv);
    } else if (strcmp(cmd, "source") == 0) {
        cmd_source(argc, argv);
    } else if (strcmp(cmd, "whoami") == 0) {
        cmd_whoami();
    } else if (strcmp(cmd, "date") == 0) {
        cmd_date(argc, argv);
    } else if (strcmp(cmd, "dmesg") == 0) {
        cmd_dmesg();
    } else if (strcmp(cmd, "dev") == 0) {
        cmd_dev(argc, argv);
    } else if (strcmp(cmd, "stty") == 0) {
        cmd_stty(argc, argv);
    } else if (strcmp(cmd, "ifconfig") == 0) {
        cmd_ifconfig(argc, argv);
    } else if (strcmp(cmd, "ping") == 0) {
        cmd_ping(argc, argv);
    } else if (strcmp(cmd, "udp") == 0) {
        cmd_udp(argc, argv);
#ifdef UCS_WITH_PKGMAN
    } else if (strcmp(cmd, "pkgman") == 0) {
        pkgman_main(argc - 1, argv + 1);
#endif
    } else if (strcmp(cmd, "ata") == 0) {
        if (argc > 2 && strcmp(argv[1], "read") == 0) {
            // pass "lba sectors" as a single string argument
            char argbuf[SHELL_LINE_MAX];
            argbuf[0] = '\0';
            size_t pos = 0;
            size_t len2 = strlen(argv[2]);
            for (size_t i = 0; i < len2 && pos < sizeof(argbuf) - 1; i++) argbuf[pos++] = argv[2][i];
            if (pos < sizeof(argbuf) - 1) argbuf[pos++] = ' ';
            if (argc > 3) {
                size_t len3 = strlen(argv[3]);
                for (size_t i = 0; i < len3 && pos < sizeof(argbuf) - 1; i++) argbuf[pos++] = argv[3][i];
            }
            argbuf[pos] = '\0';
            cmd_ata_read(argbuf);
        } else {
            kprintf("usage: ata read <lba> <sectors>\n");
        }
    } else {
        shell_run_external(argc, argv);
    }
}

void shell_run(void)
{
    char line[SHELL_LINE_MAX];
    char columns[16];
    char rows[16];

    /* Publish the active terminal size so user programs and builtins can
     * query it ($COLUMNS/$LINES, 'stty size', TIOCGWINSZ). The size tracks
     * the active screen: framebuffer text grid when present, else VGA 80x25. */
    ksnprintf(columns, sizeof(columns), "COLUMNS=%d", console_columns());
    ksnprintf(rows, sizeof(rows), "LINES=%d", console_rows());
    env_set("COLUMNS", columns + strlen("COLUMNS="));
    env_set("LINES", rows + strlen("LINES="));

    kprintf("UCS shell ready. Type 'help' for commands.\n");
    for (;;) {
        shell_print_prompt();
        int len = shell_readline(line, sizeof(line));
        if (len > 0) {
            shell_history_add(line);
            shell_execute(line);
        }
    }
}
