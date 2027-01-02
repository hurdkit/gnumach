/*
 * Copyright (C) 2019 Free Software Foundation, Inc.
 *
 * This file is part of GNU Mach.
 *
 * GNU Mach is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2, or (at your option)
 * any later version.
 *
 * GNU Mach is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111, USA.
 */

#include <sys/types.h>
#include <i386/ipl.h>
#include <machine/irq.h>
#include <i386/fpu.h>
#include <i386/hardclock.h>
#include <i386at/kd.h>
#include <i386at/idt.h>
#include <i386/pio.h>
#include <i386/pit.h>
#include <i386/pic.h> /* only for macros */
#include <i386/smp.h>
#include <mach/machine.h>
#include <kern/mach_clock.h>
#include <kern/printf.h>
#include <kern/timer.h>
#include <kern/lock.h>
#include <kern/macros.h>
#include <device/irq_status.h>

int timer_pin;
int pic_mode = ACPI_PICMODE_APIC;

uint32_t lapic_timer_val = 0;
uint32_t calibrated_ticks = 0;

spl_t curr_ipl[NCPUS] = {0};
int spl_init = 0;

def_simple_lock_irq_data(static, ioapic_lock)	/* Lock for non-atomic window accesses to ioapic */

/* Track how many GSIs each IOAPIC handles so ioapic_toggle() and
 * ioapic_irq_eoi() can route to the correct IOAPIC on systems with
 * multiple IOAPICs.  Populated by ioapic_configure(). */
static int ioapic_gsis_counts[MAX_IOAPICS];
static int ioapic_nioapics = 1;

int iunit[NINTR] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
                    16, 17, 18, 19, 20, 21, 22, 23,
		    24, 25, 26, 27, 28, 29, 30, 31,
		    /* 2nd IOAPIC */
		    32, 33, 34, 35, 36, 37, 38, 39,
		    40, 41, 42, 43, 44, 45, 46, 47,
		    48, 49, 50, 51, 52, 53, 54, 55,
		    56, 57, 58, 59, 60, 61, 62, 63 };

interrupt_handler_fn ivect[NINTR] = {
    /* 00 */	(interrupt_handler_fn)hardclock,
    /* 01 */	kdintr,		/* kdintr, ... */
    /* 02 */	intnull,
    /* 03 */	intnull,	/* lnpoll, comintr, ... */

    /* 04 */	intnull,	/* comintr, ... */
    /* 05 */	intnull,	/* comintr, wtintr, ... */
    /* 06 */	intnull,	/* fdintr, ... */
    /* 07 */	intnull,	/* qdintr, ... */

    /* 08 */	intnull,
    /* 09 */	intnull,	/* ether */
    /* 10 */	intnull,
    /* 11 */	intnull,

    /* 12 */	intnull,
    /* 13 */	fpintr,		/* always */
    /* 14 */	intnull,	/* hdintr, ... */
    /* 15 */	intnull,	/* ??? */

    /* 16 */	intnull,	/* PIRQA */
    /* 17 */	intnull,	/* PIRQB */
    /* 18 */	intnull,	/* PIRQC */
    /* 19 */	intnull,	/* PIRQD */
    /* 20 */	intnull,	/* PIRQE */
    /* 21 */	intnull,	/* PIRQF */
    /* 22 */	intnull,	/* PIRQG */
    /* 23 */	intnull,	/* PIRQH */

    /* 24 */	intnull,
    /* 25 */	intnull,
    /* 26 */	intnull,
    /* 27 */	intnull,
    /* 28 */	intnull,
    /* 29 */	intnull,
    /* 30 */	intnull,
    /* 31 */	intnull,

    /* 32 */	intnull,
    /* 33 */	intnull,
    /* 34 */	intnull,
    /* 35 */	intnull,
    /* 36 */	intnull,
    /* 37 */	intnull,
    /* 38 */	intnull,
    /* 39 */	intnull,
    /* 40 */	intnull,
    /* 41 */	intnull,
    /* 42 */	intnull,
    /* 43 */	intnull,
    /* 44 */	intnull,
    /* 45 */	intnull,
    /* 46 */	intnull,
    /* 47 */	intnull,
    /* 48 */	intnull,
    /* 49 */	intnull,
    /* 50 */	intnull,
    /* 51 */	intnull,
    /* 52 */	intnull,
    /* 53 */	intnull,
    /* 54 */	intnull,
    /* 55 */	intnull,

    /* 56 */	intnull,
    /* 57 */	intnull,
    /* 58 */	intnull,
    /* 59 */	intnull,
    /* 60 */	intnull,
    /* 61 */	intnull,
    /* 62 */	intnull,
    /* 63 */	intnull,
};

struct irqinfo irqinfo[NINTR];

void
picdisable(void)
{
    int i;

    asm("cli");
    for (i = 0; i < NCPUS; i++)
        curr_ipl[i] = SPLHI;

    /*
    ** Disable PIC
    */
    outb ( PIC_SLAVE_OCW, PICS_MASK );
    outb ( PIC_MASTER_OCW, PICM_MASK );
}

void
intnull(int unit_dev)
{
    printf("intnull(%d)\n", unit_dev);
}

static uint32_t
ioapic_read(uint8_t id, uint8_t reg)
{
    volatile ApicIoUnit *ioapic = apic_get_ioapic(id)->ioapic;
    ioapic->select.r = reg;
    return ioapic->window.r;
}

static void
ioapic_write(uint8_t id, uint8_t reg, uint32_t value)
{
    volatile ApicIoUnit *ioapic = apic_get_ioapic(id)->ioapic;
    ioapic->select.r = reg;
    ioapic->window.r = value;
}

/* Write the high word first because mask bit is in low word */
static void
ioapic_write_entry(int apic, int pin, struct ioapic_route_entry e)
{
    union ioapic_route_entry_union entry = {{0, 0}};

    entry.both = e;
    ioapic_write(apic, APIC_IO_REDIR_HIGH(pin), entry.hi);
    ioapic_write(apic, APIC_IO_REDIR_LOW(pin), entry.lo);
}

/* When toggling the interrupt via mask, read and write the low word only,
 * and select it once: each access is slow, and in a virtual machine it is a
 * trip to the host */
static void
ioapic_toggle_entry(unsigned int apic, unsigned int pin, unsigned int mask)
{
    volatile ApicIoUnit *ioapic = apic_get_ioapic(apic)->ioapic;
    union ioapic_route_entry_union entry;

    spl_t s = simple_lock_irq(&ioapic_lock);
    ioapic->select.r = APIC_IO_REDIR_LOW(pin);
    entry.lo = ioapic->window.r;
    entry.both.mask = mask & 0x1;
    ioapic->window.r = entry.lo;
    simple_unlock_irq(s, &ioapic_lock);
}

static int
ioapic_version(int apic)
{
    return (ioapic_read(apic, APIC_IO_VERSION) >> APIC_IO_VERSION_SHIFT) & 0xff;
}

static int
ioapic_gsis(int apic)
{
    return ((ioapic_read(apic, APIC_IO_VERSION) >> APIC_IO_ENTRIES_SHIFT) & 0xff) + 1;
}

/* How many pins of an IOAPIC can be used when its first pin is GSI BASE.
 * irqinfo and the vectors have room for NINTR interrupts, and an IOAPIC can
 * have more pins than that.  Mask the pins without a place here, since
 * nothing else will touch them */
static int
ioapic_usable_gsis(int apic, int base)
{
    union ioapic_route_entry_union entry = {{0, 0}};
    int ngsis = ioapic_gsis(apic);
    int usable = MIN(ngsis, NINTR - base);
    int pin;

    entry.both.mask = IOAPIC_MASK_DISABLED;
    for (pin = usable; pin < ngsis; pin++)
        ioapic_write_entry(apic, pin, entry.both);

    if (usable < ngsis)
        printf("IOAPIC %d has %d pins, of which %d are used\n",
               apic, ngsis, usable);

    return usable;
}

/* Wait until TICKS clock ticks have come, and return at the last one */
static void
wait_for_ticks(unsigned long ticks)
{
    unsigned long start = *(volatile unsigned long *)&elapsed_ticks;

    while (*(volatile unsigned long *)&elapsed_ticks - start < ticks)
        cpu_pause();
}

static uint32_t
timer_measure_10x_apic_hz(void)
{
    uint32_t start = 0xffffffff;

    printf("timer calibration...");

    /* Begin at a tick, a part of one would make the result too high */
    wait_for_ticks(1);

    /* Set APIC timer */
    lapic->init_count.r = start;

    /* Delay for 10 ticks (10 * 1/hz seconds) */
    wait_for_ticks(10);

    /* Stop APIC timer */
    lapic->lvt_timer.r |= LAPIC_DISABLE;

    printf(" done\n");

    return start - lapic->cur_count.r;
}

void
calibrate_lapic_timer(void)
{
    spl_t s;

    /* Set one-shot timer */
    lapic->divider_config.r = LAPIC_TIMER_DIVIDE_2;
    lapic->lvt_timer.r = IOAPIC_INT_BASE;

    /* Measure number of APIC timer ticks in 10 mach ticks
     * divide by 10 because we want to know how many in 1 tick */
    if (!calibrated_ticks) {
        s = splhigh();
        spl0();
        calibrated_ticks = timer_measure_10x_apic_hz() / 10;
        splx(s);
    }
}

/*
 * Rewrite the full periodic setup of the local timer.  Used at
 * boot and to put the tick back after tickless idle masked the
 * timer on this CPU, the counter phase restarts from a full
 * period, which costs at most one tick of quantum granularity
 * after an idle stretch.
 */
void
lapic_timer_resume(void)
{
    /* Set up counter */
    lapic->init_count.r = calibrated_ticks;
    lapic->divider_config.r = LAPIC_TIMER_DIVIDE_2;

    /* Set the timer to interrupt periodically on remapped timer GSI */
    lapic->lvt_timer.r = IOAPIC_INT_BASE | LAPIC_TIMER_PERIODIC;

    /* Some buggy hardware requires this set again */
    lapic->divider_config.r = LAPIC_TIMER_DIVIDE_2;
}

void
lapic_enable_timer(void)
{
    lapic_timer_resume();

    /* Enable interrupts for the first time */
    printf("LAPIC timer configured on cpu%d\n", cpu_number());
}

/*
 * Find which IOAPIC handles a given pin (IRQ number).
 * Returns the IOAPIC index and sets *local_pin to the pin index within
 * that IOAPIC.  Returns -1 if no IOAPIC handles the pin.
 */
static int
ioapic_find_apic(int pin, int *local_pin)
{
    int apic;
    int offset = 0;

    for (apic = 0; apic < ioapic_nioapics; apic++) {
        int ngsis = ioapic_gsis_counts[apic];
        if (pin < offset + ngsis) {
            *local_pin = pin - offset;
            return apic;
        }
        offset += ngsis;
    }
    return -1;
}

void
ioapic_toggle(unsigned int pin, unsigned int mask)
{
    int apic, local_pin;

    apic = ioapic_find_apic(pin, &local_pin);
    if (apic < 0) {
        printf("ioapic_toggle: pin %d not handled by any IOAPIC\n", pin);
        return;
    }
    ioapic_toggle_entry(apic, local_pin, mask);
}

/* Tell an IOAPIC which has no EOI register the end of a level-triggered
 * interrupt which the local APIC has taken for an edge-triggered one, and for
 * which its own EOI therefore does not go to the IOAPIC.  Without that the
 * pin would never interrupt again. */
static void
ioapic_simulate_eoi(int pin)
{
    volatile ApicIoUnit *ioapic;
    union ioapic_route_entry_union oldentry, entry;
    int apic, local_pin;

    apic = ioapic_find_apic(pin, &local_pin);
    if (apic < 0) {
        printf("ioapic_irq_eoi: pin %d not handled by any IOAPIC\n", pin);
        return;
    }

    /* Decide masking before taking ioapic_lock: irq_disable_count_held
     * takes the per-irq lock, and __disable_irq nests the locks the
     * other way round (per-irq lock, then ioapic_lock via mask_irq). */
    int keep_masked = irq_disable_count_held (pin);

    ioapic = apic_get_ioapic(apic)->ioapic;
    spl_t s = simple_lock_irq(&ioapic_lock);

    /* Mask the pin and change to edge triggered */
    ioapic->select.r = APIC_IO_REDIR_LOW(local_pin);
    entry.lo = ioapic->window.r;
    oldentry = entry;
    entry.both.mask = IOAPIC_MASK_DISABLED;
    entry.both.trigger = IOAPIC_EDGE_TRIGGERED;
    ioapic->window.r = entry.lo;

    /* Restore level entry, keeping the pin masked while the per-irq
     * disable nesting count (i386/i386/irq.c) is held: the shared
     * irq masking keeps the line masked until every alive entry
     * acknowledged, and a level line that is still asserted re-fires
     * straight out of this EOI when the restore leaves the pin
     * unmasked. The cpu then livelocks in the interrupt path before
     * any thread can run. */
    if (keep_masked)
        oldentry.both.mask = IOAPIC_MASK_DISABLED;
    ioapic->window.r = oldentry.lo;

    simple_unlock_irq(s, &ioapic_lock);
}

void
ioapic_irq_eoi(int pin)
{
    boolean_t level = (irqinfo[pin].trigger == IOAPIC_LEVEL_TRIGGERED);
    boolean_t simulate = FALSE;

    if (level && has_irq_specific_eoi) {
        int local_pin;
        int apic = ioapic_find_apic(pin, &local_pin);

        if (apic >= 0)
            apic_get_ioapic(apic)->ioapic->eoi.r = irqinfo[pin].vector;
    } else if (level) {
        /* The EOI of the local APIC goes on to the IOAPIC if it has taken
         * the interrupt for a level-triggered one, and nothing else is
         * needed then.  It notes that for each vector.  Look before the
         * EOI, after which the next interrupt can change it. */
        int vector = irqinfo[pin].vector;

        simulate = !((lapic->tmr[vector / 32].r >> (vector % 32)) & 1);
    }

    lapic_eoi ();

    if (simulate)
        ioapic_simulate_eoi (pin);
}

static unsigned int
override_irq(IrqOverrideData *override, union ioapic_route_entry_union *entry)
{
    if (override->flags & APIC_IRQ_OVERRIDE_TRIGGER_MASK) {
        entry->both.trigger = (override->flags & APIC_IRQ_OVERRIDE_LEVEL_TRIGGERED) ?
                              IOAPIC_LEVEL_TRIGGERED : IOAPIC_EDGE_TRIGGERED;
    } else {
        if (override->bus == 0) {
            /* ISA is edge-triggered by default */
            entry->both.trigger = IOAPIC_EDGE_TRIGGERED;
        } else {
            entry->both.trigger = IOAPIC_LEVEL_TRIGGERED;
        }
    }

    if (override->flags & APIC_IRQ_OVERRIDE_POLARITY_MASK) {
        entry->both.polarity = (override->flags & APIC_IRQ_OVERRIDE_ACTIVE_LOW) ?
                               IOAPIC_ACTIVE_LOW : IOAPIC_ACTIVE_HIGH;
    } else {
        if (override->bus == 0) {
            /* EISA is active-low for level-triggered interrupts */
            if (entry->both.trigger == IOAPIC_LEVEL_TRIGGERED) {
                entry->both.polarity = IOAPIC_ACTIVE_LOW;
            } else {
                entry->both.polarity = IOAPIC_ACTIVE_HIGH;
            }
        }
    }
    printf("IRQ override: pin=%d gsi=%d trigger=%s polarity=%s\n",
           override->irq, override->gsi,
           entry->both.trigger == IOAPIC_LEVEL_TRIGGERED ? "LEVEL" : "EDGE",
           entry->both.polarity == IOAPIC_ACTIVE_LOW ? "LOW" : "HIGH");

    return override->gsi;
}

void
ioapic_configure(void)
{
    /* Assume first IO APIC maps to GSI base 0 */
    int gsi, apic = 0, pin;
    IrqOverrideData *irq_over;
    int timer_gsi;
    int version = ioapic_version(apic);
    int ngsis = ioapic_usable_gsis(apic, 0);
    int ngsis2 = 0;

    ioapic_nioapics = apic_get_num_ioapics();
    ioapic_gsis_counts[0] = ngsis;

    if (version >= 0x20) {
        has_irq_specific_eoi = 1;
    }

    printf("IOAPIC version 0x%x\n", version);

    /* Disable IOAPIC interrupts and set spurious interrupt */
    lapic->spurious_vector.r = IOAPIC_SPURIOUS_BASE;

    union ioapic_route_entry_union entry = {{0, 0}};

    entry.both.delvmode = IOAPIC_FIXED;
    entry.both.destmode = IOAPIC_PHYSICAL;
    entry.both.mask = IOAPIC_MASK_DISABLED;
    /* This does not use apic_id_mask because
     * the IOAPIC seems to use what is actually set
     * in lapic's apic_id register.
     */
    entry.both.dest = lapic->apic_id.r >> 24;

    /* ISA legacy IRQs */
    for (pin = 0; pin < 14; pin++) {
        gsi = pin;

        /* Legacy interrupts are on rising edge */
        entry.both.trigger = IOAPIC_EDGE_TRIGGERED;
        entry.both.polarity = IOAPIC_ACTIVE_HIGH;

        if ((irq_over = acpi_get_irq_override(pin))) {
            gsi = override_irq(irq_over, &entry);
        }
        entry.both.vector = IOAPIC_INT_BASE + gsi;
        ioapic_write_entry(apic, pin, entry.both);

        irqinfo[pin].vector = entry.both.vector;
        irqinfo[pin].trigger = entry.both.trigger;

        /* Set initial state to masked */
        mask_irq(pin);

        /* Timer workaround for x86 */
        if (pin == 0) {
            /* Save timer info */
            timer_gsi = gsi;
        } else {
            /* Remap timer irq */
            if (gsi == timer_gsi) {
                timer_pin = pin;
                /* Remap GSI base to timer pin so ivect[0] is the timer */
                entry.both.vector = IOAPIC_INT_BASE;
                ioapic_write_entry(apic, timer_pin, entry.both);
                /* Mask the duplicate pin 0 as we will be using timer_pin */
                mask_irq(0);
            }
        }
    }

    /* 14,15 and PCI IRQs PIRQ A-H */
    for (pin = 14; pin < ngsis; pin++) {
        gsi = pin;

        /* ACPI interrupts default to level-triggered active-low */
        entry.both.trigger = IOAPIC_LEVEL_TRIGGERED;
        entry.both.polarity = IOAPIC_ACTIVE_LOW;

        if ((irq_over = acpi_get_irq_override(pin))) {
            gsi = override_irq(irq_over, &entry);
        }
        entry.both.vector = IOAPIC_INT_BASE + gsi;
        ioapic_write_entry(apic, pin, entry.both);

        irqinfo[pin].vector = entry.both.vector;
        irqinfo[pin].trigger = entry.both.trigger;

        /* Set initial state to masked */
        mask_irq(pin);
    }

    printf("IOAPIC 0 configured with GSI 0-%d\n", ngsis - 1);

    /* Second IOAPIC */
    if (apic_get_num_ioapics() > 1) {
        apic = 1;
        ngsis2 = ioapic_usable_gsis(apic, ngsis);
        ioapic_gsis_counts[1] = ngsis2;

        for (pin = 0; pin < ngsis2; pin++) {
            gsi = pin + ngsis;

            /* Defaults */
            entry.both.trigger = IOAPIC_LEVEL_TRIGGERED;
            entry.both.polarity = IOAPIC_ACTIVE_LOW;

            if ((irq_over = acpi_get_irq_override(pin + ngsis))) {
                gsi = override_irq(irq_over, &entry);
            }
            entry.both.vector = IOAPIC_INT_BASE + gsi;
            ioapic_write_entry(apic, pin, entry.both);

            irqinfo[pin + ngsis].vector = entry.both.vector;
            irqinfo[pin + ngsis].trigger = entry.both.trigger;

            /* Set initial state to masked */
            mask_irq(pin + ngsis);
        }

        printf("IOAPIC 1 configured with GSI %d-%d\n", ngsis, ngsis + ngsis2 - 1);
    }

    /* Start the IO APIC receiving interrupts */
    lapic_setup();
    lapic_enable();
}
