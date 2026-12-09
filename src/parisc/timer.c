// Internal timer
//
// Copyright (C) 2008-2013  Kevin O'Connor <kevin@koconnor.net>
//
// This file may be distributed under the terms of the GNU LGPLv3 license.

#include "config.h" // CONFIG_*
#include "x86.h" // rdtscll()
#include "util.h" // timer_setup
#include "parisc/pdc.h"

// Setup internal timers.
void
timer_setup(void)
{
}

void
pmtimer_setup(u16 ioport)
{
}

/*
 * CR16 arithmetic helpers.
 *
 * PAGE0->mem_10msec holds CR16 ticks per 10 ms as an unsigned 32-bit value
 * (2,500,000 at 250 MHz, 7,500,000 at 750 MHz, 10,000,000 at 1000 MHz).
 * Computing count * PAGE0->mem_10msec in 32-bit unsigned arithmetic wraps
 * at 2^32 for moderate counts (e.g. >= 573 at 750 MHz, >= 430 at 1000 MHz),
 * turning a wait into a much shorter remainder.
 *
 * Because timer_check() compares (s32)(now - end), no single wait can exceed
 * 2^31 - 1 ticks (2.147 s at 1000 MHz, 2.86 s at 750 MHz). Longer single-wait
 * requests are capped to TIMER_MAX_TICKS rather than wrapping into immediate
 * expiry, mdelay() walks long sleeps in 500 ms chunks, and callers needing
 * longer deadlines use timer_calc2_ms() / timer_check2().
 */
#define TIMER_MAX_TICKS 0x7fffffffU

static u32 ticks_cap(u64 ticks)
{
    return ticks > TIMER_MAX_TICKS ? TIMER_MAX_TICKS : (u32)ticks;
}

/* Ticks for count units, where 10 ms holds units_per_10ms units
 * (10 for ms, 10000 for us, 10000000 for ns). */
static u32 ticks_from(u64 count, u64 units_per_10ms)
{
    return ticks_cap(count * PAGE0->mem_10msec / units_per_10ms);
}

// Return the number of milliseconds in 'ticks' number of timer irqs.
u32 ticks_to_ms(u32 ticks)
{
    return (u32)((u64)ticks * 10 / PAGE0->mem_10msec);
}


u32 ticks_from_ms(u32 ms)
{
    return ticks_from(ms, 10);
}


/****************************************************************
 * Internal timer reading
 ****************************************************************/

u32 TimerLast VARLOW;

// Sample the current timer value.
static u32
timer_read(void)
{
    return rdtscll();
}

// Check if the current time is past a previously calculated end time.
int
timer_check(u32 end)
{
    return (s32)(timer_read() - end) > 0;
}

static void
timer_sleep(u32 diff)
{
    u32 start = timer_read();
    u32 end = start + diff;
    while (!timer_check(end))
        /* idle wait */;
}

void ndelay(u32 count) {
    timer_sleep(ticks_from(count, 10000000));
}
void udelay(u32 count) {
    timer_sleep(ticks_from(count, 10000));
}
void mdelay(u32 count) {
    /* 500 ms per chunk stays under the 2^31 horizon up to 4000 MHz. */
    while (count) {
        u32 step = count > 500 ? 500 : count;
        timer_sleep(ticks_from(step, 10));
        count -= step;
    }
}

void nsleep(u32 count) {
    ndelay(count);
}
void usleep(u32 count) {
    udelay(count);
}
void msleep(u32 count) {
    mdelay(count);
}

// Return the TSC value that is 'msecs' time in the future.
u32
timer_calc(u32 msecs)
{
    return ticks_from(msecs, 10) + timer_read();
}
u32
timer_calc_usec(u32 usecs)
{
    return ticks_from(usecs, 10000) + timer_read();
}

void
timer_calc2_ms(struct wait_t *w, u32 msecs)
{
    w->usecs = msecs / 1000;
    w->end = msecs % 1000;
    if (w->end == 0) {
        if (w->usecs == 0) {
            w->end = timer_calc(0);
            return;
        }
        w->end = 1000;
        w->usecs -= 1;
    }
    w->end = timer_calc(w->end);
}

int
timer_check2(struct wait_t *w)
{
    s32 remain;

    /* return 1 if timed out */
    remain = (s32)(timer_read() - w->end);
    if (remain <= 0)
        return 0;
    if (w->usecs == 0)
        return 1;
    w->usecs -= 1;
    w->end = timer_calc(1000);
    return 0;
}

void
pit_setup(void)
{
}
