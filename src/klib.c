/*
 * klib.c - minimal freestanding helpers: memory functions and kernel log.
 * The log goes to a RAM buffer (printed by main() once back under TOS)
 * and, when available, to the emulator through NatFeats NF_STDERR.
 */
#include "kernel.h"

#define LOG_SIZE 16384

static char log_buf[LOG_SIZE];
static uint32_t log_len;
static int log_full;
static long nf_stderr_id;

void *memset(void *d, int c, size_t n)
{
    uint8_t *p = d;
    while (n--)
        *p++ = (uint8_t)c;
    return d;
}

void *memcpy(void *d, const void *s, size_t n)
{
    uint8_t *dp = d;
    const uint8_t *sp = s;
    while (n--)
        *dp++ = *sp++;
    return d;
}

void klog_init(void)
{
    log_len = 0;
    log_full = 0;
    log_buf[0] = 0;
    nf_stderr_id = nf_detect() ? nf_id("NF_STDERR") : 0;
}

const char *klog_buffer(void)
{
    return log_buf;
}

struct out {
    char *buf;
    uint32_t len, cap;
};

static void put(struct out *o, char c)
{
    if (o->len + 1 < o->cap)
        o->buf[o->len++] = c;
}

static void put_num(struct out *o, uint32_t v, unsigned base, int width,
                    char pad, int neg)
{
    char tmp[12];
    int n = 0;
    do {
        unsigned d = v % base;
        tmp[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
        v /= base;
    } while (v);
    if (neg)
        tmp[n++] = '-';
    while (width-- > n)
        put(o, pad);
    while (n)
        put(o, tmp[--n]);
}

/* Supports %s %c %d %u %x with optional '0' flag and width; 'l' ignored. */
static void vformat(struct out *o, const char *fmt, va_list ap)
{
    for (; *fmt; fmt++) {
        if (*fmt != '%') {
            put(o, *fmt);
            continue;
        }
        fmt++;
        char pad = ' ';
        int width = 0;
        if (*fmt == '0') {
            pad = '0';
            fmt++;
        }
        while (*fmt >= '0' && *fmt <= '9')
            width = width * 10 + (*fmt++ - '0');
        if (*fmt == 'l')
            fmt++;
        switch (*fmt) {
        case 's': {
            const char *s = va_arg(ap, const char *);
            while (*s)
                put(o, *s++);
            break;
        }
        case 'c':
            put(o, (char)va_arg(ap, int));
            break;
        case 'd': {
            int32_t v = va_arg(ap, int32_t);
            put_num(o, v < 0 ? (uint32_t)-v : (uint32_t)v, 10, width, pad, v < 0);
            break;
        }
        case 'u':
            put_num(o, va_arg(ap, uint32_t), 10, width, pad, 0);
            break;
        case 'x':
            put_num(o, va_arg(ap, uint32_t), 16, width, pad, 0);
            break;
        case '%':
            put(o, '%');
            break;
        default:
            put(o, '?');
            break;
        }
    }
}

void klog(const char *fmt, ...)
{
    char line[160];
    struct out o = { line, 0, sizeof(line) };
    va_list ap;

    va_start(ap, fmt);
    vformat(&o, fmt, ap);
    va_end(ap);
    put(&o, '\n');
    line[o.len] = 0;

    /* Whole lines only. When the next line does not fit, a marker line
     * ends the buffer and later lines go to NatFeats only. */
    if (!log_full) {
        static const char full[] = "[log buffer full, the rest is lost]\n";
        if (log_len + o.len + sizeof(full) <= LOG_SIZE) {
            memcpy(log_buf + log_len, line, o.len);
            log_len += o.len;
        } else {
            memcpy(log_buf + log_len, full, sizeof(full) - 1);
            log_len += sizeof(full) - 1;
            log_full = 1;
        }
        log_buf[log_len] = 0;
    }

    if (nf_stderr_id)
        nf_call(nf_stderr_id, line);
}
