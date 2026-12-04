/*
 * dsp.c - DSP56001 driver (68030 side of the host port) and client of the
 * resident DSP monitor (dsp/monitor.a56).
 *
 * Host port, 68030 side (byte registers at 0xFFFFA200):
 *   +0 ICR  +1 CVR  +2 ISR (bit 0 RXDF, bit 1 TXDE)  +3 IVR
 *   +5..+7  24-bit data (high, middle, low); the low byte is transferred
 *           last, which commits the word.
 * A long access at +4 moves the 24-bit word in two bus cycles; the byte at
 * +4 itself is unused (ignored on write, masked on read).
 *
 * Reset: bit 4 of YM2149 port A (register 14). After reset the DSP
 * bootstrap ROM reads 512 words from the host port into P:$0000-$01FF and
 * starts at P:$0000.
 */
#include "kernel.h"
#include "dsp_monitor.h"

#define DSPH(off)       (*(volatile uint8_t *)(0xFFFFA200u + (off)))
#define DSPH_DATA       (*(volatile uint32_t *)0xFFFFA204u)
#define DSPH_ISR        2
#define ISR_RXDF        0x01u
#define ISR_TXDE        0x02u

#define PSG_SELECT      (*(volatile uint8_t *)0xFFFF8800u)
#define PSG_WRITE       (*(volatile uint8_t *)0xFFFF8802u)
#define PSG_PORT_A      14
#define PORTA_DSP_RESET 0x10u

#define DSP_TIMEOUT     2000000u    /* polling iterations before giving up */

static int dsp_wait(uint8_t bit)
{
    for (uint32_t n = DSP_TIMEOUT; n; n--)
        if (DSPH(DSPH_ISR) & bit)
            return 0;
    return -1;
}

int dsp_write(uint32_t w)
{
    if (dsp_wait(ISR_TXDE))
        return -1;
    DSPH_DATA = w & 0x00FFFFFFu;
    return 0;
}

int dsp_read(uint32_t *w)
{
    if (dsp_wait(ISR_RXDF))
        return -1;
    *w = DSPH_DATA & 0x00FFFFFFu;
    return 0;
}

static void psg_port_a_set(int on)
{
    uint16_t sr = irq_save();
    uint8_t a;

    PSG_SELECT = PSG_PORT_A;
    a = PSG_SELECT;
    PSG_WRITE = on ? (uint8_t)(a | PORTA_DSP_RESET) : (uint8_t)(a & ~PORTA_DSP_RESET);
    irq_restore(sr);
}

static void wait_ticks(uint32_t n)
{
    uint32_t t = HZ200;
    while (HZ200 - t < n)
        ;
}

/* Pulse the DSP reset line. The DSP is then waiting for its bootstrap. */
void dsp_reset(void)
{
    psg_port_a_set(1);
    wait_ticks(2);
    psg_port_a_set(0);
    wait_ticks(2);
}

/* Reset the DSP, bootstrap the monitor and wait for its HELLO. */
int dsp_boot(uint32_t *hello)
{
    dsp_reset();
    for (uint32_t i = 0; i < DSP_MONITOR_LEN; i++)
        if (dsp_write(dsp_monitor[i]))
            return -1;
    if (dsp_read(hello))
        return -2;
    return *hello == DSP_MONITOR_HELLO ? 0 : -3;
}

int dsp_ping(uint32_t x, uint32_t *reply)
{
    if (dsp_write(DSP_MONITOR_CMD_PING) || dsp_write(x) || dsp_read(reply))
        return -1;
    return *reply == ((x ^ DSP_MONITOR_PING_XOR) & 0x00FFFFFFu) ? 0 : -2;
}

/* Load n >= 1 words at P:addr. */
int dsp_load(uint32_t addr, const uint32_t *words, uint32_t n)
{
    uint32_t ack;

    if (n == 0)
        return -3;
    if (dsp_write(DSP_MONITOR_CMD_LOAD) || dsp_write(addr) || dsp_write(n))
        return -1;
    for (uint32_t i = 0; i < n; i++)
        if (dsp_write(words[i]))
            return -1;
    if (dsp_read(&ack))
        return -1;
    return ack == n ? 0 : -2;
}

/* Start the module at P:addr; the caller then speaks the module protocol
 * and finishes with dsp_call_end(). */
int dsp_call(uint32_t addr)
{
    return dsp_write(DSP_MONITOR_CMD_CALL) || dsp_write(addr) ? -1 : 0;
}

int dsp_call_end(void)
{
    uint32_t done;

    if (dsp_read(&done))
        return -1;
    return done == DSP_MONITOR_DONE ? 0 : -2;
}
