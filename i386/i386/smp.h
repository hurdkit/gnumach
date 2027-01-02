/* smp.h - i386 SMP controller for Mach. Header file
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

#ifndef _SMP_H_
#define _SMP_H_

#include <stdint.h>

#include <mach/boolean.h>
#include <mach/machine/vm_types.h>

int smp_init(void);
void smp_remote_ast(int cpu);
void smp_pmap_update(int cpu);
void smp_io_perm_update(int cpu);
void lapic_error_interrupt(void);
int smp_startup_cpus(unsigned bsp_apic_id, phys_addr_t start_eip);

/* Bound startup and IPI waits so a failed target cannot wedge the sender. */
#define SMP_STARTUP_TIMEOUT_US (5 * 1000000)
#define SMP_STARTUP_POLL_US 100
#define SMP_IPI_DELIVERY_SPINS 1000000

#define cpu_pause() asm volatile ("pause" : : : "memory")
#define STARTUP_VECTOR_SHIFT	(20 - 8)

/* KVM paravirtualized spinlock support.
 *
 * KVM exposes KVM_FEATURE_PV_UNHALT (bit 7 of EBX in CPUID leaf 0x40000001)
 * to indicate that it supports paravirtualized spinlocks.  When available,
 * spinning vCPUs write their APIC ID to MSR_KVM_PV_SPINLOCK so the hypervisor
 * can yield them instead of burning CPU time in a busy loop.
 */
#define KVM_FEATURE_PV_UNHALT	(1 << 7)	/* CPUID 0x40000001, EBX bit 7 */
extern boolean_t pv_spinlock_enabled;

/* KVM paravirtualized EOI support.
 *
 * KVM exposes KVM_FEATURE_PV_EOI (bit 6 of EAX in CPUID leaf
 * 0x40000001). When enabled, each CPU registers the physical
 * address of its percpu.pv_eoi word through MSR_KVM_PV_EOI_EN;
 * the host sets bit 0 of the word on interrupt delivery, and
 * lapic_eoi() clears the bit to acknowledge without an MMIO
 * write (and the VM exit that write causes). The guest must
 * fall back to the MMIO EOI whenever the bit is clear. */
#define KVM_FEATURE_PV_EOI	(1 << 6)	/* CPUID 0x40000001, EAX bit 6 */
#define KVM_PV_EOI_BIT		0
extern volatile boolean_t pv_eoi_enabled;

/* Probe all KVM paravirtualization features used here (PV
 * spinlocks, PV EOI): verify the KVM signature at leaf
 * 0x40000000, then read leaf 0x40000001 once. Called from
 * smp_init() (spinlocks must be known before APs start) and
 * from lapic_setup() on UP kernels, where smp_init() never
 * runs. Pure and idempotent: safe to call repeatedly and
 * concurrently from several CPUs. */
void kvm_detect_features(void);
boolean_t kvm_signature_present(void);

/* Register this CPU's pv_eoi word with the host. Called once per
 * CPU after APIC setup; a no-op when the feature is absent. */
void pv_eoi_init_cpu(void);

#endif
