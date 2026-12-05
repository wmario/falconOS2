/*
 * main.c - user-mode PRG front end. Calls the kernel through Supexec,
 * then, once TOS owns the machine again, prints the kernel log with GEMDOS
 * and writes it to LOG_NAME in the current directory (the PRG's folder
 * when started from the desktop).
 */
#include "kernel.h"

#define LOG_NAME "SKEL.LOG"

#define TOS_CLOBBERS "d1", "d2", "a0", "a1", "a2", "memory", "cc"

static long gemdos_w(uint16_t fn)
{
    register long r __asm__("d0");
    __asm__ volatile("move.w %1,-(%%sp)\n\ttrap #1\n\taddq.l #2,%%sp"
                     : "=r"(r) : "d"(fn) : TOS_CLOBBERS);
    return r;
}

static long gemdos_wl(uint16_t fn, uint32_t arg)
{
    register long r __asm__("d0");
    __asm__ volatile("move.l %2,-(%%sp)\n\tmove.w %1,-(%%sp)\n\t"
                     "trap #1\n\taddq.l #6,%%sp"
                     : "=r"(r) : "d"(fn), "r"(arg) : TOS_CLOBBERS);
    return r;
}

static long xbios_wl(uint16_t fn, uint32_t arg)
{
    register long r __asm__("d0");
    __asm__ volatile("move.l %2,-(%%sp)\n\tmove.w %1,-(%%sp)\n\t"
                     "trap #14\n\taddq.l #6,%%sp"
                     : "=r"(r) : "d"(fn), "r"(arg) : TOS_CLOBBERS);
    return r;
}

/* Fcreate(name, attr) */
static long gemdos_lw(uint16_t fn, uint32_t l, uint16_t w)
{
    register long r __asm__("d0");
    __asm__ volatile("move.w %3,-(%%sp)\n\tmove.l %2,-(%%sp)\n\t"
                     "move.w %1,-(%%sp)\n\ttrap #1\n\taddq.l #8,%%sp"
                     : "=r"(r) : "d"(fn), "r"(l), "d"(w) : TOS_CLOBBERS);
    return r;
}

/* Fclose(handle) */
static long gemdos_ww(uint16_t fn, uint16_t w)
{
    register long r __asm__("d0");
    __asm__ volatile("move.w %2,-(%%sp)\n\tmove.w %1,-(%%sp)\n\t"
                     "trap #1\n\taddq.l #4,%%sp"
                     : "=r"(r) : "d"(fn), "d"(w) : TOS_CLOBBERS);
    return r;
}

/* Fwrite(handle, count, buf) */
static long gemdos_wll(uint16_t fn, uint16_t w, uint32_t l1, uint32_t l2)
{
    register long r __asm__("d0");
    __asm__ volatile("move.l %4,-(%%sp)\n\tmove.l %3,-(%%sp)\n\t"
                     "move.w %2,-(%%sp)\n\tmove.w %1,-(%%sp)\n\t"
                     "trap #1\n\tlea 12(%%sp),%%sp"
                     : "=r"(r) : "d"(fn), "d"(w), "r"(l1), "r"(l2) : TOS_CLOBBERS);
    return r;
}

#define Cconws(s)       gemdos_wl(0x09, (uint32_t)(s))
#define Cnecin()        gemdos_w(0x08)
#define Supexec(f)      xbios_wl(38, (uint32_t)(f))
#define Fcreate(n, a)   gemdos_lw(0x3C, (uint32_t)(n), (a))
#define Fclose(h)       gemdos_ww(0x3E, (uint16_t)(h))
#define Fwrite(h, n, b) gemdos_wll(0x40, (uint16_t)(h), (n), (uint32_t)(b))

static long log_fd = -1;    /* GEMDOS handle of LOG_NAME, or < 0 */
static long log_err;        /* first file error, 0 if none */

static uint32_t str_len(const char *s)
{
    uint32_t n = 0;
    while (s[n])
        n++;
    return n;
}

/* One CR/LF-terminated line to the console and to the log file. */
static void out_line(const char *line)
{
    long n = (long)str_len(line), w;

    Cconws(line);
    if (log_fd < 0)
        return;
    w = Fwrite(log_fd, (uint32_t)n, line);
    if (w != n) {                   /* error, or short write (disk full) */
        log_err = w < 0 ? w : -1;
        Fclose(log_fd);
        log_fd = -1;
    }
}

/* Print the kernel log, converting '\n' to CR/LF for the TOS console. */
static void print_log(const char *s)
{
    char line[164];
    uint32_t n = 0;

    for (; *s; s++) {
        if (*s == '\n' || n >= sizeof(line) - 3) {
            line[n++] = '\r';
            line[n++] = '\n';
            line[n] = 0;
            out_line(line);
            n = 0;
            if (*s == '\n')
                continue;
        }
        line[n++] = *s;
    }
}

int main(void)
{
    long r;

    Cconws("FalconOS2 - booting from TOS\r\n");
    r = Supexec(kentry);

    /* Opened only now: the kernel has given the machine back to TOS. */
    log_fd = Fcreate(LOG_NAME, 0);
    if (log_fd < 0)
        log_err = log_fd;
    print_log(klog_buffer());
    if (log_fd >= 0 && Fclose(log_fd) < 0 && !log_err)
        log_err = -1;
    if (log_err)
        Cconws("Log file " LOG_NAME " NOT written (GEMDOS error).\r\n");
    else
        Cconws("Log written to " LOG_NAME ".\r\n");
    Cconws(r == 0 ? "Done. Press a key.\r\n" : "FAILED. Press a key.\r\n");
    Cnecin();
    return (int)r;
}
