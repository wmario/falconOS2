/*
 * main.c - user-mode PRG front end. Calls the kernel through Supexec,
 * then prints the kernel log with GEMDOS once TOS owns the machine again.
 */
#include "kernel.h"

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

#define Cconws(s)   gemdos_wl(0x09, (uint32_t)(s))
#define Cnecin()    gemdos_w(0x08)
#define Supexec(f)  xbios_wl(38, (uint32_t)(f))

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
            Cconws(line);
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

    Cconws("FalconOS skeleton - booting from TOS\r\n");
    r = Supexec(kentry);
    print_log(klog_buffer());
    Cconws(r == 0 ? "Done. Press a key.\r\n" : "FAILED. Press a key.\r\n");
    Cnecin();
    return (int)r;
}
