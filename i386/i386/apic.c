/* apic.c - APIC controller management for Mach.
   Copyright (C) 2020 Free Software Foundation, Inc.
   Written by Almudena Garcia Jurado-Centurion

   This file is part of GNU Mach.

   GNU Mach is free software; you can redistribute it and/or modify it
   under the terms of the GNU General Public License as published by
   the Free Software Foundation; either version 2, or (at your option)
   any later version.

   GNU Mach is distributed in the hope that it will be useful, but
   WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
   General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111, USA. */

#include <i386/apic.h>
#include <mach/boolean.h>
#include <i386/cpu.h>
#include <i386/locore.h>
#include <i386/smp.h>
#include <kern/processor.h>
#include <i386/percpu.h>
#include <i386at/idt.h>
#include <kern/counters.h>
#include <string.h>
#include <vm/vm_kern.h>
#include <kern/printf.h>
#include <kern/kalloc.h>
#include <kern/lock.h>

/*
 * Period of HPET timer in nanoseconds
 */
uint32_t hpet_period_nsec;

/*
 * This dummy structure is needed so that CPU_NUMBER can be called
 * before the lapic pointer is initialized to point to the real Local Apic.
 * It causes the apic_id to be faked as 0, which is the master processor.
 */
static ApicLocalUnit dummy_lapic = {0};
volatile ApicLocalUnit* lapic = &dummy_lapic;

/* Set by the first processor before it starts the others, see
 * lapic_enable_x2apic. */
boolean_t lapic_x2apic = FALSE;

/* This lookup table of [apic_id] -> kernel_id is initially populated with zeroes
 * so every lookup results in master processor until real kernel ids are populated.
 */
int cpu_id_lut[UINT8_MAX + 1] = {0};

ApicInfo apic_data;

/* xAPIC: This is supposed to be an 8 bit mask.  On some platforms it needs to be a
 * lower 4 bit mask because the chipset only matches on 4 bits of the id when doing IPIs.
 * The cpuid accessor and lapic may report full 8 bit id so always & with this mask when
 * reading the APIC id.  Increases to 8 bits if no workaround is required.
*/
uint8_t apic_id_mask = 0xf;

/*
 * apic_data_init: initialize the apic_data structures to preliminary values.
 * Reserve memory to the lapic list dynamic vector.
 * Returns 0 if success, -1 if error.
 */
int
apic_data_init(void)
{
    int i;

    apic_data.cpu_lapic_list = NULL;
    apic_data.ncpus = 0;
    apic_data.nioapics = 0;
    apic_data.nirqoverride = 0;
    apic_data.capacity = 0;

    /* Reserve the vector memory for the maximum number of processors. */
    apic_data.cpu_lapic_list = (uint16_t*) kalloc(NCPUS*sizeof(uint16_t));

    /* If the memory reserve fails, return -1 to advice about the error. */
    if (apic_data.cpu_lapic_list == NULL)
        return -1;

    apic_data.capacity = NCPUS;

    for (i = 0; i <= UINT8_MAX; i++)
        cpu_id_lut[i] = -1;

    return 0;
}

/*
 * apic_lapic_init: initialize lapic pointer to the memory common address.
 * Receives as input a pointer to the virtual memory address, previously mapped in a page.
 */
void
apic_lapic_init(ApicLocalUnit* lapic_ptr)
{
    lapic = lapic_ptr;
}

/*
 * apic_add_cpu: add a new lapic/cpu entry to the cpu_lapic list.
 * Receives as input the lapic's APIC ID.
 * Returns 0 if accepted, -1 if the list is full.
 */
int
apic_add_cpu(uint16_t apic_id)
{
    if (apic_data.ncpus >= apic_data.capacity)
        return -1;

    apic_data.cpu_lapic_list[apic_data.ncpus] = apic_id;
    apic_data.ncpus++;

    return 0;
}

/*
 * apic_add_ioapic: add a new ioapic entry to the ioapic list.
 * Receives as input an ioapic_data structure, filled with the IOAPIC entry's data.
 */
void
apic_add_ioapic(IoApicData ioapic)
{
    apic_data.ioapic_list[apic_data.nioapics] = ioapic;
    apic_data.nioapics++;
}

/*
 * apic_add_irq_override: add a new IRQ to the irq_override list.
 * Receives as input an irq_override_data structure, filled with the IRQ entry's data.
 */
void
apic_add_irq_override(IrqOverrideData irq_over)
{
    apic_data.irq_override_list[apic_data.nirqoverride] = irq_over;
    apic_data.nirqoverride++;
}

IrqOverrideData *
acpi_get_irq_override(uint8_t pin)
{
    int i;

    for (i = 0; i < apic_data.nirqoverride; i++) {
        if (apic_data.irq_override_list[i].irq == pin) {
            return &apic_data.irq_override_list[i];
        }
    }
    return NULL;
}

/*
 * apic_get_cpu_apic_id: returns the apic_id of a cpu.
 * Receives as input the kernel ID of a CPU.
 */
int
apic_get_cpu_apic_id(int kernel_id)
{
    if (kernel_id < 0 || kernel_id >= apic_data.capacity)
        return -1;

    return apic_data.cpu_lapic_list[kernel_id];
}


/*
 * apic_get_cpu_kernel_id: returns the kernel_id of a cpu.
 * Receives as input the APIC ID of a CPU.
 */
int
apic_get_cpu_kernel_id(uint16_t apic_id)
{
    return cpu_id_lut[apic_id];
}

/* apic_get_lapic: returns a reference to the common memory address for Local APIC. */
volatile ApicLocalUnit*
apic_get_lapic(void)
{
    return lapic;
}

/*
 * apic_get_ioapic: returns the IOAPIC identified by its kernel ID.
 * Receives as input the IOAPIC's Kernel ID.
 * Returns a ioapic_data structure pointer with the IOAPIC's data.
 */
struct IoApicData *
apic_get_ioapic(int kernel_id)
{
    if (kernel_id < MAX_IOAPICS)
        return &apic_data.ioapic_list[kernel_id];
    return NULL;
}

/* apic_get_numcpus: returns the current number of cpus. */
uint8_t
apic_get_numcpus(void)
{
    return apic_data.ncpus;
}

/* apic_get_num_ioapics: returns the current number of ioapics. */
uint8_t
apic_get_num_ioapics(void)
{
    return apic_data.nioapics;
}

/* apic_get_total_gsis: returns the total number of GSIs in the system. */
int
apic_get_total_gsis(void)
{
    int id;
    int gsis = 0;

    for (id = 0; id < apic_get_num_ioapics(); id++)
        gsis += apic_get_ioapic(id)->ngsis;

    return gsis;
}

/*
 * apic_get_current_cpu: returns the apic_id of current cpu.
 */
int
apic_get_current_cpu(void)
{
    unsigned int eax, ebx, ecx, edx;
    eax = 1;
    ecx = 0;
    cpuid(eax, ebx, ecx, edx);
    return (ebx >> 24) & apic_id_mask;
}


/*
 * apic_refit_cpulist: adjust the size of cpu_lapic array to fit the real number of cpus
 * instead the maximum number.
 *
 * Returns 0 if success, -1 if error.
 */
int apic_refit_cpulist(void)
{
    uint16_t* old_list = apic_data.cpu_lapic_list;
    uint16_t* new_list = NULL;
    uint16_t old_capacity = apic_data.capacity;

    if (old_list == NULL || apic_data.ncpus == 0
        || apic_data.ncpus > old_capacity)
        return -1;

    new_list = (uint16_t*) kalloc(apic_data.ncpus*sizeof(uint16_t));

    if (new_list == NULL)
        return -1;

    for (int i = 0; i < apic_data.ncpus; i++)
        new_list[i] = old_list[i];

    apic_data.cpu_lapic_list = new_list;
    apic_data.capacity = apic_data.ncpus;
    kfree((vm_offset_t) old_list, old_capacity*sizeof(uint16_t));

    return 0;
}

/*
 * apic_generate_cpu_id_lut: Generate lookup table of cpu kernel ids from apic ids
 */
void apic_generate_cpu_id_lut(void)
{
    int i, apic_id;

    for (i = 0; i < apic_data.ncpus; i++) {
        apic_id = apic_get_cpu_apic_id(i);
        if (apic_id >= 0)
            cpu_id_lut[apic_id] = i;
        else
            printf("apic_get_cpu_apic_id(%d) failed...\n", i);
    }
}

/*
 * apic_print_info: shows the list of Local APIC and IOAPIC.
 * Shows each CPU and IOAPIC, with Its Kernel ID and APIC ID.
 */
void apic_print_info(void)
{
    int i;
    int ncpus, nioapics;

    ncpus = apic_get_numcpus();
    nioapics = apic_get_num_ioapics();

    uint16_t lapic_id;
    uint16_t ioapic_id;

    IoApicData *ioapic;

    printf("CPUS:\n");
    for (i = 0; i < ncpus; i++) {
        lapic_id = apic_get_cpu_apic_id(i);
        printf(" CPU %d - APIC ID %x - addr=0x%p\n", i, lapic_id, apic_get_lapic());
    }

    printf("IOAPICS:\n");
    for (i = 0; i < nioapics; i++) {
        ioapic = apic_get_ioapic(i);
        if (!ioapic) {
            printf("ERROR: invalid IOAPIC ID %x\n", i);
        } else {
            ioapic_id = ioapic->apic_id;
            printf(" IOAPIC %d - APIC ID %x - addr=0x%p\n", i, ioapic_id, ioapic->ioapic);
        }
    }
}

void apic_send_ipi(unsigned dest_shorthand, unsigned deliv_mode, unsigned dest_mode, unsigned level, unsigned trig_mode, unsigned vector, unsigned dest_id)
{
    IcrLReg icrl_values = { .r = 0 };
    IcrHReg icrh_values = { .r = 0 };

    icrl_values.destination_shorthand = dest_shorthand;
    icrl_values.delivery_mode = deliv_mode;
    icrl_values.destination_mode = dest_mode;
    icrl_values.level = level;
    icrl_values.trigger_mode = trig_mode;
    icrl_values.vector = vector;

    if (lapic_x2apic) {
        /* This write does not wait until the other processors can see what
         * has been written before it, and that is what they are to look at. */
        asm volatile("mfence; lfence" : : : "memory");
        wrmsr(LAPIC_MSR(icr_low), ((uint64_t) dest_id << 32) | icrl_values.r);
        return;
    }

    icrh_values.destination_field = dest_id;
    lapic_write(icr_high, icrh_values.r);
    lapic_write(icr_low, icrl_values.r);
}

void
lapic_enable(void)
{
    lapic_write(spurious_vector, lapic_read(spurious_vector) | LAPIC_ENABLE);
#if NCPUS > 1
    /* A disabled APIC keeps these masked.  So the start of the other
     * processors, which looks at the errors itself, is not disturbed. */
    lapic_write(lvt_error, CALL_APIC_ERROR);
#endif
}

void
lapic_disable(void)
{
    lapic_write(spurious_vector, lapic_read(spurious_vector) & ~LAPIC_ENABLE);
}

void
fix_apic_id_mask(void)
{
    if (lapic_read(version) & APIC_VERSION_HAS_EXT_APIC_SPACE) {
        /* Extended registers beyond 0x3f0 are present */
        if (lapic_read(extended_feature) & APIC_EXT_FEATURE_HAS_8BITID) {
            /* 8 bit APIC ids are supported on this local APIC */
            if (!(lapic_read(extended_control) & APIC_EXT_CTRL_ENABLE_8BITID)) {
                printf("WARNING: Only 4 bit APIC ids\n");
                apic_id_mask = 0xf;
                return;
            }
        }
    }

    printf("8 bit APIC ids\n");
    apic_id_mask = 0xff;
}

/* Whether the IOAPICs have an EOI register.  Set by ioapic_configure before
 * the first local APIC is set up. */
int has_irq_specific_eoi = 0;

/*
 * Put the local APIC of this processor into x2APIC mode, where its registers
 * are MSRs.  In a virtual machine that is much cheaper: the host need not
 * decode an instruction for each access, and an interrupt to another processor
 * is one access instead of three.
 *
 * Without interrupt remapping, a real machine need not deliver the interrupts
 * of the IOAPICs to a local APIC in this mode.  KVM does.
 */
static void
lapic_enable_x2apic(void)
{
    if (!CPU_HAS_FEATURE(CPU_FEATURE_X2APIC) || !kvm_signature_present())
        return;

    wrmsr(APIC_MSR, rdmsr(APIC_MSR) | APIC_MSR_ENABLE | APIC_MSR_X2APIC);
    if (!lapic_x2apic)
        printf("Local APICs in x2APIC mode\n");
    lapic_x2apic = TRUE;
}

void
lapic_setup(void)
{
    unsigned long flags;
    volatile uint32_t dummy;
    int cpu = cpu_number_slow();

    cpu_intr_save(&flags);

    lapic_enable_x2apic();

    /* In x2APIC mode there is no choice of the model, and the logical ID
     * follows from the APIC ID. */
    if (!lapic_x2apic) {
        /* Flat model */
        dummy = lapic_read(dest_format);
        lapic_write(dest_format, 0xffffffff);

        /* Every 8th cpu is in the same logical group */
        dummy = lapic_read(logical_dest);
        lapic_write(logical_dest, APIC_LOGICAL_ID(cpu) << 24);
    }

    dummy = lapic_read(lvt_lint0);
    lapic_write(lvt_lint0, dummy | LAPIC_DISABLE);
    dummy = lapic_read(lvt_lint1);
    lapic_write(lvt_lint1, dummy | LAPIC_DISABLE);
    dummy = lapic_read(lvt_performance_monitor);
    lapic_write(lvt_performance_monitor, dummy | LAPIC_DISABLE);
    if (cpu > 0)
      {
        dummy = lapic_read(lvt_timer);
        lapic_write(lvt_timer, dummy | LAPIC_DISABLE);
      }
    dummy = lapic_read(task_pri);
    lapic_write(task_pri, 0);

    /* Enable LAPIC to send or recieve IPI/SIPIs.  If the IOAPICs have no
     * EOI register, the EOI of a level-triggered interrupt has to go on
     * to them from here, see ioapic_irq_eoi. */
    dummy = lapic_read(spurious_vector);
    lapic_write(spurious_vector, IOAPIC_SPURIOUS_BASE
			     | (has_irq_specific_eoi
				? LAPIC_ENABLE_DIRECTED_EOI : 0));

    lapic_write(error_status, 0);

    cpu_intr_restore(flags);

    /* Register PV EOI for this CPU now that its LAPIC is live.
     * kvm_detect_features() is pure and idempotent, so calling
     * it here covers UP kernels (where smp_init() never runs)
     * as well as re-confirming the result on each AP;
     * pv_eoi_init_cpu() is a no-op without the KVM feature.
     * Interrupts arriving between the clear-and-register in
     * pv_eoi_init_cpu() are safe: the host bit is still 0, so
     * lapic_eoi() takes the MMIO path until registration. */
    kvm_detect_features();
    pv_eoi_init_cpu();
}

void
lapic_eoi(void)
{
    /* KVM PV EOI: the host set KVM_PV_EOI_BIT in this CPU's
     * pv_eoi word when it delivered the interrupt we are
     * acknowledging. Clearing the bit completes the EOI without
     * the LAPIC MMIO write (and its VM exit). The test-and-clear
     * must be atomic with respect to the host setting the bit
     * again for the next interrupt, hence the locked btr; a
     * plain load-and-store could lose a delivery that lands
     * between the two. Falls through to the MMIO EOI whenever
     * PV EOI is off or the bit was not set (interrupt delivered
     * before registration, or a spurious call). The host only
     * sets the bit when it is safe (single ISR bit, no IRR
     * pending, vector not handled by the IOAPIC), so nested
     * interrupts and IOAPIC-bound vectors always take the MMIO
     * path below; no nesting guard is needed on this side. */
    {
        volatile boolean_t eoi_on = pv_eoi_enabled;

        if (eoi_on)
            {
                volatile unsigned long *word = percpu_ptr(unsigned long, pv_eoi);
                unsigned long was_set;

                asm volatile("lock btr %2, %1; setc %b0"
                             : "=q" (was_set), "+m" (*word)
                             : "n" (KVM_PV_EOI_BIT)
                             : "cc", "memory");
                if (was_set)
                    {
                        counter(c_pv_eoi_hits++);
                        return;
                    }
                counter(c_pv_eoi_misses++);
            }
    }

    lapic_write(eoi, 0);
}

#define HPET32(x) *((volatile uint32_t *)((uint8_t *)hpet_addr + x))
#define HPET_CAP_PERIOD			0x04
#define HPET_CFG			0x10
# define HPET_CFG_ENABLE		(1 << 0)
# define HPET_LEGACY_ROUTE		(1 << 1)
#define HPET_COUNTER			0xf0
#define HPET_T0_CFG			0x100
# define HPET_T0_32BIT_MODE		(1 << 8)
# define HPET_T0_VAL_SET		(1 << 6)
# define HPET_T0_TYPE_PERIODIC		(1 << 3)
# define HPET_T0_INT_ENABLE		(1 << 2)
#define HPET_T0_COMPARATOR		0x108

#define FSEC_PER_NSEC			1000000
#define NSEC_PER_USEC			1000

/* High precision clock reads for mach_clock, see kern/mach_clock.h.
   The 32 bit main counter wraps after a few tens of seconds, the
   wrap extended nanosecond base renews on every read so callers see
   one monotonic value as long as no read gap outlasts a full wrap.
   Reading the counter and extending the base are one step under
   hpet_lock: a reader which is overtaken in between, by the clock
   interrupt or another processor, would take the difference to the
   later reading for a whole round of the counter.  */
def_simple_lock_irq_data(static, hpet_lock)
static uint32_t hpet_ns_last;
static uint64_t hpet_ns_base;

/* This function sets up the HPET timer to be in
 * 32 bit periodic mode and not generating any interrupts.
 * The timer counts upwards and when it reaches 0xffffffff it
 * wraps to zero.  The timer ticks at a constant rate in nanoseconds which
 * is stored in hpet_period_nsec variable.
 */
/* Programs the free running counter, no interrupts.  Returns
   TRUE when the HPET is readable, FALSE when none was mapped.  */
boolean_t
hpet_init(void)
{
    uint32_t period;
    uint32_t val;

    if (hpet_addr == 0) {
        printf("HPET not available\n");
        return FALSE;
    }

    /* Find out how often the HPET ticks in nanoseconds */
    period = HPET32(HPET_CAP_PERIOD);
    hpet_period_nsec = period / FSEC_PER_NSEC;
    printf("HPET ticks every %d nanoseconds\n", hpet_period_nsec);

    /* Disable HPET and legacy interrupt routing mode */
    val = HPET32(HPET_CFG);
    val = val & ~(HPET_LEGACY_ROUTE | HPET_CFG_ENABLE);
    HPET32(HPET_CFG) = val;

    /* Clear the counter */
    HPET32(HPET_COUNTER) = 0;

    /* Set up 32 bit periodic timer with no interrupts */
    val = HPET32(HPET_T0_CFG);
    val = (val & ~HPET_T0_INT_ENABLE) | HPET_T0_32BIT_MODE | HPET_T0_TYPE_PERIODIC | HPET_T0_VAL_SET;
    HPET32(HPET_T0_CFG) = val;

    /* Set comparator to max */
    HPET32(HPET_T0_COMPARATOR) = 0xffffffff;

    /* Enable the HPET */
    HPET32(HPET_CFG) |= HPET_CFG_ENABLE;

    /* The wrap extension state, hpc_init publishes the read.  */
    hpet_ns_last = HPET32(HPET_COUNTER);
    hpet_ns_base = 0;

    printf("HPET enabled\n");
    return TRUE;
}

void
hpet_udelay(uint32_t us)
{
    uint32_t start, now;
    uint32_t max_delay_us = 0xffffffff / NSEC_PER_USEC;

    if (us > max_delay_us) {
        printf("HPET ERROR: Delay too long, %d usec, truncating to %d usec\n",
               us, max_delay_us);
        us = max_delay_us;
    }

    /* Convert us to HPET ticks */
    us = (us * NSEC_PER_USEC) / hpet_period_nsec;

    start = HPET32(HPET_COUNTER);
    do {
        now = HPET32(HPET_COUNTER);
    } while (now - start < us);
}

void
hpet_mdelay(uint32_t ms)
{
    hpet_udelay(ms * 1000);
}

uint64_t
hpet_clock_read_ns(void)
{
    uint32_t now;
    uint64_t ns;
    spl_t s;

    s = simple_lock_irq(&hpet_lock);
    now = HPET32(HPET_COUNTER);
    hpet_ns_base += (uint64_t)(now - hpet_ns_last) * hpet_period_nsec;
    hpet_ns_last = now;
    ns = hpet_ns_base;
    simple_unlock_irq(s, &hpet_lock);

    return ns;
}