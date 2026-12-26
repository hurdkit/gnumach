/*
 * Mach Operating System
 * Copyright (c) 1991,1990,1989, 1988 Carnegie Mellon University
 * All Rights Reserved.
 *
 * Permission to use, copy, modify and distribute this software and its
 * documentation is hereby granted, provided that both the copyright
 * notice and this permission notice appear in all copies of the
 * software, derivative works or modified versions, and any portions
 * thereof, and that both notices appear in supporting documentation.
 *
 * CARNEGIE MELLON ALLOWS FREE USE OF THIS SOFTWARE IN ITS "AS IS"
 * CONDITION.  CARNEGIE MELLON DISCLAIMS ANY LIABILITY OF ANY KIND FOR
 * ANY DAMAGES WHATSOEVER RESULTING FROM THE USE OF THIS SOFTWARE.
 *
 * Carnegie Mellon requests users of this software to return to
 *
 *  Software Distribution Coordinator  or  Software.Distribution@CS.CMU.EDU
 *  School of Computer Science
 *  Carnegie Mellon University
 *  Pittsburgh PA 15213-3890
 *
 * any improvements or extensions that they make and grant Carnegie Mellon
 * the rights to redistribute these changes.
 */
/*
 *	File:	model_dep.c
 *	Author:	Avadis Tevanian, Jr., Michael Wayne Young
 *
 *	Copyright (C) 1986, Avadis Tevanian, Jr., Michael Wayne Young
 *
 *	Basic initialization for I386 - ISA bus machines.
 */

#include <inttypes.h>
#include <string.h>

#include <device/cons.h>

#include <mach/vm_param.h>
#include <mach/vm_prot.h>
#include <mach/machine.h>
#include <mach/machine/multiboot.h>
#include <mach/machine/multiboot2.h>
#include <mach/xen.h>

#include <kern/assert.h>
#include <kern/cpu_number.h>
#include <kern/debug.h>
#include <kern/mach_clock.h>
#include <kern/macros.h>
#include <kern/printf.h>
#include <kern/sched_prim.h>
#include <kern/startup.h>
#include <kern/smp.h>
#include <sys/types.h>
#include <vm/vm_page.h>
#include <i386/fpu.h>
#include <i386/gdt.h>
#include <i386/ktss.h>
#include <i386/kvmclock.h>
#include <i386/ldt.h>
#include <i386/spl.h>
#include <i386/mp_desc.h>
#include <i386/pit.h>
#include <i386/pmap.h>
#include <i386/proc_reg.h>
#include <i386/vm_param.h>
#include <i386/locore.h>
#include <i386/model_dep.h>
#include <i386/smp.h>
#include <i386/seg.h>
#include <i386at/acpi_parse_apic.h>
#include <i386at/autoconf.h>
#include <i386at/biosmem.h>
#include <i386at/elf.h>
#include <i386at/idt.h>
#include <i386at/int_init.h>
#include <i386at/kd.h>
#include <i386at/rtc.h>
#include <i386at/mbinfo.h>
#include <i386at/model_dep.h>
#include <machine/irq.h>

#ifdef	MACH_XEN
#include <xen/console.h>
#include <xen/store.h>
#include <xen/evt.h>
#include <xen/xen.h>
#endif	/* MACH_XEN */

#if	ENABLE_IMMEDIATE_CONSOLE
#include "immc.h"
#endif	/* ENABLE_IMMEDIATE_CONSOLE */

/* Location of the kernel's symbol table.
   Both of these are 0 if none is available.  */
#if MACH_KDB
#include <ddb/db_sym.h>
#include <i386/db_interface.h>

#ifndef MACH_XEN
/* ELF section header */
static unsigned elf_shdr_num;
static vm_size_t elf_shdr_size;
static vm_offset_t elf_shdr_addr;
static unsigned elf_shdr_shndx;
#endif

#endif /* MACH_KDB */

#define RESERVED_BIOS 0x10000

/* A copy of the multiboot info structure passed by the boot loader.  */
#ifdef MACH_XEN
struct start_info boot_info;
#ifdef MACH_PSEUDO_PHYS
unsigned long *mfn_list;
#if VM_MIN_KERNEL_ADDRESS != LINEAR_MIN_KERNEL_ADDRESS
unsigned long *pfn_list = (void*) PFN_LIST;
#endif
#endif	/* MACH_PSEUDO_PHYS */
#if VM_MIN_KERNEL_ADDRESS != LINEAR_MIN_KERNEL_ADDRESS
unsigned long la_shift = VM_MIN_KERNEL_ADDRESS;
#endif
#else	/* MACH_XEN */
struct multiboot_raw_info boot_info;
#endif	/* MACH_XEN */

/* Command line supplied to kernel.  */
char *kernel_cmdline = "";

extern char	version[];

/* Realmode temporary GDT */
extern struct pseudo_descriptor gdt_descr_tmp;

/* Realmode relocated jmp */
extern uint32_t apboot_jmp_offset;

/* If set, reboot the system on ctrl-alt-delete.  */
boolean_t	rebootflag = FALSE;	/* exported to kdintr */

#ifdef LINUX_DEV
extern void linux_init(void);
#endif

/*
 * Initialize the high precision clock.  Every assignment of
 * hpclock_read_ns lives here, the clock implementations only
 * prepare their hardware and expose their read.  kvmclock wins
 * when the hypervisor has it, otherwise the HPET counter is the
 * fallback.  Runs after acpi_apic_init, its MADT walk maps the
 * HPET block.
 */
static void
hpc_init(void)
{
#ifdef MACH_HYP
	hpclock_read_ns = xen_clock_read_ns;
#else	/* MACH_HYP */
	if (kvmclock_init())
		hpclock_read_ns = kvmclock_read_ns;
	else {
#if defined(APIC)
		if (hpet_init())
			hpclock_read_ns = hpet_clock_read_ns;
#elif defined(AT386) || defined(ATX86_64)
		/*
		 * Without the APIC nothing mapped the HPET yet.  Only a
		 * free running counter is programmed, no interrupt and no
		 * APIC, so bring it up on PIC builds too and keep the high
		 * precision clock readable.
		 */
		acpi_hpet_discover();
		if (hpet_init())
			hpclock_read_ns = hpet_clock_read_ns;
#endif
	}

#endif	/* MACH_HYP */

	/*
	 * One place, whatever clock won: rebase the per tick
	 * reference to the current read.  The epoch of the winner
	 * differs from the zero initial value and the first read
	 * must not charge the difference to a gap.
	 */
	if (hpclock_read_ns != NULL)
		last_hpc_read = hpclock_read_ns();
}

/*
 * Find devices.  The system is alive.
 */
void machine_init(void)
{
	/*
	 * Make more free memory.
	 *
	 * This is particularly important for the Linux drivers which
	 * require available DMA memory.
	 */
	biosmem_free_usable();

	/*
	 * Set up to use floating point.
	 */
	init_fpu();

#ifdef MACH_HYP
	hyp_init();
	hpc_init();
#else	/* MACH_HYP */
#if defined(APIC)
	int err;

	err = acpi_apic_init();
	if (err) {
		panic("GNU Mach: APIC initialization failed (%d: %s)",
		      err, acpi_error_string(err));
	}
#endif
	/*
	 * Pick the high precision clock before anything reads it.
	 */
	hpc_init();
	acpi_poweroff_init();
#if (NCPUS > 1)
	smp_init();
#endif
	init_irqs();
#if defined(APIC)
	ioapic_configure();
#endif
	clkstart();

	/*
	 * Initialize the console.
	 */
	cninit();

#ifdef LINUX_DEV
	/*
	 * Initialize Linux drivers.
	 */
	linux_init();
#endif
	/*
	 * Find the devices
	 */
	probeio();
#endif	/* MACH_HYP */

	/*
	 * Get the time
	 */
	inittodr();

#ifndef MACH_HYP
	/*
	 * Tell the BIOS not to clear and test memory.
	 */
	*(unsigned short *)phystokv(0x472) = 0x1234;
#endif	/* MACH_HYP */

#if VM_MIN_KERNEL_ADDRESS == 0
	/*
	 * Unmap page 0 to trap NULL references.
	 *
	 * Note that this breaks accessing some BIOS areas stored there.
	 */
	pmap_unmap_page_zero();
#endif

#ifndef MACH_XEN
#if NCPUS > 1
	/*
	 * Patch the realmode gdt with the correct offset and the first jmp to
	 * protected mode with the correct target.
	 */
#ifdef __i386__
	gdt_descr_tmp.linear_base += apboot_addr;
	apboot_jmp_offset += apboot_addr;
#endif
#ifdef __x86_64__
	/* Section .boot.text is located at a 32 bit offset.
	 * To access it here, we need to add KERNEL_MAP_BASE to pointers. */
	*(uint32_t *)phystokv(&gdt_descr_tmp.linear_base) += apboot_addr;
	*(uint32_t *)phystokv(&apboot_jmp_offset) += apboot_addr;
#endif
#endif
#endif
}

/* Conserve power on processor CPU.  */
#include <i386/tickless.h>

#ifndef	MACH_HYP
/*
 * Called at splsched by the idle thread of CPU, which came from spl0:
 * go back to spl0 and halt until the next interrupt, unless there is
 * something to do already.
 *
 * Whoever gives an idle processor work does so before sending it an
 * interrupt, and that interrupt leaves no other trace.  So the look for
 * work must be done with interrupts off, and they must stay off until
 * the hlt: sti takes effect after the instruction which follows it.
 */
void machine_halt_if_idle (int cpu)
{
  if (idle_has_work (cpu))
    (void) spl0 ();
  else
    {
      curr_ipl[cpu] = SPL0;
      asm volatile ("sti; hlt" : : : "memory");
    }
}
#endif	/* MACH_HYP */

void machine_idle (int cpu)
{
#ifdef	MACH_HYP
  hyp_idle();
#else	/* MACH_HYP */
  assert (cpu == cpu_number ());
#if	MACH_TICKLESS
  if (tickless_machine_idle ())
    return;
#endif
  (void) splsched ();
  machine_halt_if_idle (cpu);
#endif	/* MACH_HYP */
}

void machine_relax (void)
{
	asm volatile ("rep; nop" : : : "memory");
}

/*
 * Halt a cpu.
 */
void halt_cpu(void)
{
#ifdef	MACH_HYP
	hyp_halt();
#else	/* MACH_HYP */
	asm volatile("cli");
	while (TRUE)
	  asm volatile ("hlt" : : : "memory");
#endif	/* MACH_HYP */
}

/*
 * Halt the system or reboot.
 */
typedef enum {
	HALT_ACTION_HALT,
	HALT_ACTION_REBOOT,
	HALT_ACTION_POWEROFF,
} halt_action_t;

static void __attribute__ ((noreturn))
halt_system(halt_action_t action)
{
	if (action == HALT_ACTION_REBOOT) {
#ifdef	MACH_HYP
	    hyp_reboot();
#endif	/* MACH_HYP */
	    kdreboot();
	}
	else {
	    boolean_t acpi_requested = FALSE;

	    rebootflag = TRUE;
#ifdef	MACH_HYP
	    hyp_halt();
#else	/* MACH_HYP */
	    if (action == HALT_ACTION_POWEROFF)
		acpi_requested = acpi_poweroff();
#endif	/* MACH_HYP */
	    if (acpi_requested) {
		/*
		 * The ACPI S5 request makes QEMU exit from its main loop.
		 * Keep the CPU idle until the host tears the VM down.
		 */
		printf("Shutdown completed successfully, ACPI power-off requested.\n");
	    } else {
		printf("Shutdown completed successfully, now in tight loop.\n");
		printf("You can safely power off the system or hit ctl-alt-del to reboot\n");
	    }
	    (void) spl0();
	}
	while (TRUE)
	  asm volatile ("hlt" : : : "memory");
}

void halt_all_cpus(void)
{
	halt_system(HALT_ACTION_HALT);
}

void reboot_all_cpus(void)
{
	halt_system(HALT_ACTION_REBOOT);
}

void poweroff_all_cpus(void)
{
	halt_system(HALT_ACTION_POWEROFF);
}

void db_halt_cpu(void)
{
	halt_all_cpus();
}

void db_reset_cpu(void)
{
	reboot_all_cpus();
}

#ifndef	MACH_HYP

static void
register_elf_shdrs_boot_data(const void *shdrs_addr,
			     uint32_t shdr_num,
			     uint32_t shdr_size)
{
	for (unsigned int i = 0; i < shdr_num; i++)
	  {
	    struct elf_shdr *shdr;

	    shdr = (struct elf_shdr *)(shdrs_addr + (i * shdr_size));

	    if ((shdr->type != ELF_SHT_SYMTAB)
		&& (shdr->type != ELF_SHT_STRTAB))
	      continue;

	    if (shdr->size != 0)
	      biosmem_register_boot_data(shdr->addr, shdr->addr + shdr->size, FALSE);
	  }
}

static void
register_mb1_boot_data(const struct multiboot_raw_info *mbi)
{
	struct multiboot_raw_module *mod;
	unsigned long tmp;
	unsigned int i;

	/* cmdline and modules are moved to a safe place by i386at_init.  */

	if ((mbi->flags & MULTIBOOT_LOADER_CMDLINE) && (mbi->cmdline != 0)) {
		biosmem_register_boot_data(mbi->cmdline,
					   mbi->cmdline
					   + strlen((void *)phystokv(mbi->cmdline)) + 1, TRUE);
	}

	if (mbi->flags & MULTIBOOT_LOADER_MODULES && mbi->mods_count) {
		i = mbi->mods_count * sizeof(struct multiboot_raw_module);
		biosmem_register_boot_data(mbi->mods_addr, mbi->mods_addr + i, TRUE);

		tmp = phystokv(mbi->mods_addr);

		for (i = 0; i < mbi->mods_count; i++) {
			mod = (struct multiboot_raw_module *)tmp + i;
			if (mod->mod_end != mod->mod_start)
				biosmem_register_boot_data(mod->mod_start, mod->mod_end, TRUE);

			if (mod->string != 0) {
				biosmem_register_boot_data(mod->string,
							   mod->string
							   + strlen((void *)phystokv(mod->string)) + 1,
							   TRUE);
			}
		}
	}

	if (mbi->flags & MULTIBOOT_LOADER_SHDR) {
		tmp = mbi->shdr_num * mbi->shdr_size;
		if (tmp != 0)
			biosmem_register_boot_data(mbi->shdr_addr, mbi->shdr_addr + tmp, FALSE);

		tmp = phystokv(mbi->shdr_addr);

		register_elf_shdrs_boot_data((const void*)tmp, mbi->shdr_num, mbi->shdr_size);
	}

	mbinfo_register_boot_data(mbi);
}

static void
register_mb2_boot_data(const struct multiboot2_raw_info *mb2_info)
{
  uint32_t tags_len = mb2_info->total_size;
  uint32_t offset = 0;

  /* Temporarily preserve the multiboot2 information structure. */
  const phys_addr_t mb2_phys = _kvtophys(mb2_info);
  biosmem_register_boot_data(mb2_phys, mb2_phys + tags_len, TRUE);

  tags_len -= offsetof(struct multiboot2_raw_info, content);

  while (offset < tags_len)
    {
      const struct multiboot2_tag *tag =
	(const struct multiboot2_tag *)(&mb2_info->content[offset]);

      switch (tag->type)
	{
	case MULTIBOOT2_TAG_TYPE_ELF_SECTIONS:
	  {
	    const struct multiboot2_tag_elf_sections *elf_tag =
	      (const struct multiboot2_tag_elf_sections *)tag;

	    register_elf_shdrs_boot_data(&elf_tag->sections,
					 elf_tag->num,
					 elf_tag->entsize);
	  }
	  break;

	case MULTIBOOT2_TAG_TYPE_MODULE:
	  {
	    const struct multiboot2_tag_module *mod_tag =
	      (const struct multiboot2_tag_module *)tag;

	    biosmem_register_boot_data(mod_tag->mod_start, mod_tag->mod_end, TRUE);
	  }
	  break;

	default:
	  break;
	}

      offset += MULTIBOOT2_NEXT_TAG_OFFSET(tag->size);
    }
}

static void
finalise_mb1_boot_info(void)
{
	vm_offset_t addr;

	/* Copy content pointed by boot_info before losing access to it when it
	 * is too far in physical memory.
	 * Also avoids leaving them in precious areas such as DMA memory.  */
	if (boot_info.flags & MULTIBOOT_CMDLINE) {
		int len = strlen ((char*)phystokv(boot_info.cmdline)) + 1;
		if (! init_alloc_aligned(round_page(len), &addr))
		  panic("could not allocate memory for multiboot command line");
		kernel_cmdline = (char*) phystokv(addr);
		memcpy(kernel_cmdline, (void *)phystokv(boot_info.cmdline), len);
		boot_info.cmdline = addr;
	}

	if (boot_info.flags & MULTIBOOT_MODS && boot_info.mods_count) {
		struct multiboot_raw_module *m;
		int i;

		if (! init_alloc_aligned(
			round_page(boot_info.mods_count * sizeof(*m)), &addr))
		  panic("could not allocate memory for multiboot modules");
		m = (void*) phystokv(addr);
		memcpy(m, (void*) phystokv(boot_info.mods_addr), boot_info.mods_count * sizeof(*m));
		boot_info.mods_addr = addr;

		for (i = 0; i < boot_info.mods_count; i++) {
			vm_size_t size = m[i].mod_end - m[i].mod_start;
			if (! init_alloc_aligned(round_page(size), &addr))
			  panic("could not allocate memory for multiboot "
				"module %d", i);
			memcpy((void*) phystokv(addr), (void*) phystokv(m[i].mod_start), size);
			m[i].mod_start = addr;
			m[i].mod_end = addr + size;

			size = strlen((char*) phystokv(m[i].string)) + 1;
			if (! init_alloc_aligned(round_page(size), &addr))
			  panic("could not allocate memory for multiboot "
				"module command line %d", i);
			memcpy((void*) phystokv(addr), (void*) phystokv(m[i].string), size);
			m[i].string = addr;
		}
	}
}

static const char* const mb2_alloc_mem_failed =
  "Cannot allocate memory for multiboot2 conversion\n";

/* Rebuild multiboot1 'boot_info' from the multiboot2 data structure. */
static void
finalise_mb2_boot_info(const struct multiboot2_raw_info *mb2_info)
{
  const uint32_t tags_len =
    (mb2_info->total_size - offsetof(struct multiboot2_raw_info, content));
  uint32_t mod_count = 0;
  uint32_t offset = 0;

  boot_info.flags = 0;

  while (offset < tags_len)
    {
      const struct multiboot2_tag *tag =
	(const struct multiboot2_tag *)&mb2_info->content[offset];

      if (tag->type == MULTIBOOT2_TAG_TYPE_MODULE)
	mod_count++;

      offset += MULTIBOOT2_NEXT_TAG_OFFSET(tag->size);
    }

  if (mod_count)
    {
      size_t mod_sz = (mod_count * sizeof(struct multiboot_raw_module));
      vm_offset_t addr;

      if (! init_alloc_aligned(round_page(mod_sz), &addr))
	panic(mb2_alloc_mem_failed);

      boot_info.mods_addr = addr;
      boot_info.flags |= MULTIBOOT_MODS;
    }

  /* Initialise to zero in all cases and increment below as each
     module is added. */
  boot_info.mods_count = 0;

  offset = 0;

  while (offset < tags_len)
    {
      const struct multiboot2_tag *tag =
	(const struct multiboot2_tag *)&mb2_info->content[offset];

      switch (tag->type)
	{
	case MULTIBOOT2_TAG_TYPE_MMAP:
	  {
	    const struct multiboot2_tag_mmap *mmap_tag =
	      (const struct multiboot2_tag_mmap *)tag;

	    const uint8_t *mb2_entries =  (const uint8_t *)mmap_tag->entries;
	    const uint8_t *mb2_entries_end =
	      mb2_entries + tag->size - offsetof(struct multiboot2_tag_mmap, entries);
	    size_t buf_sz = ((mb2_entries_end - mb2_entries)
			     / mmap_tag->entry_size
			     * sizeof(struct multiboot_raw_mmap_entry));
	    vm_offset_t addr;

	    if (! init_alloc_aligned(round_page(buf_sz), &addr))
	      panic(mb2_alloc_mem_failed);

	    struct multiboot_raw_mmap_entry* mb1_entry =
	      (struct multiboot_raw_mmap_entry *)phystokv(addr);

	    while (mb2_entries < mb2_entries_end)
	      {
		const multiboot2_memory_map_t *mb2_entry =
		  (const multiboot2_memory_map_t *)mb2_entries;

		mb1_entry->size = (sizeof(*mb1_entry) - sizeof(mb1_entry->size));
		mb1_entry->base_addr = mb2_entry->addr;
		mb1_entry->length = mb2_entry->len;
		mb1_entry->type = mb2_entry->type;

		mb2_entries += mmap_tag->entry_size;
		mb1_entry++;
	      }

	    boot_info.mmap_addr = addr;
	    boot_info.mmap_length = buf_sz;
	    boot_info.flags |= MULTIBOOT_MEM_MAP;
	  }
	  break;

	case MULTIBOOT2_TAG_TYPE_BASIC_MEMINFO:
	  {
	    const struct multiboot2_tag_basic_meminfo *bi_tag =
	      (const struct multiboot2_tag_basic_meminfo *)tag;

	    boot_info.mem_lower = bi_tag->mem_lower;
	    boot_info.mem_upper = bi_tag->mem_upper;
	    boot_info.flags |= MULTIBOOT_MEMORY;
	  }
	  break;

	case MULTIBOOT2_TAG_TYPE_CMDLINE:
	  {
	    const struct multiboot2_tag_string *cl_tag =
	      (const struct multiboot2_tag_string *)tag;

	    const size_t cl_sz = (cl_tag->size - sizeof(struct multiboot2_tag));
	    vm_offset_t addr;

	    if (! init_alloc_aligned(round_page(cl_sz), &addr))
	      panic(mb2_alloc_mem_failed);

	    memcpy((void*)phystokv(addr), cl_tag->string, cl_sz);
	    boot_info.cmdline = addr;
	    boot_info.flags |= MULTIBOOT_CMDLINE;
	  }
	  break;

	case MULTIBOOT2_TAG_TYPE_ELF_SECTIONS:
	  {
	    const struct multiboot2_tag_elf_sections *elf_tag =
	      (const struct multiboot2_tag_elf_sections *)tag;

	    const size_t sections_sz =
	      (elf_tag->size
	       - offsetof(struct multiboot2_tag_elf_sections, sections));
	    vm_offset_t addr;

	    if (! init_alloc_aligned(round_page(sections_sz), &addr))
	      panic(mb2_alloc_mem_failed);

	    memcpy((void*)phystokv(addr), elf_tag->sections, sections_sz);
	    boot_info.shdr_num = elf_tag->num;
	    boot_info.shdr_size = elf_tag->entsize;
	    boot_info.shdr_addr = addr;
	    boot_info.shdr_strndx = elf_tag->shndx;
	    boot_info.flags |= MULTIBOOT_ELF_SHDR;
	  }
	  break;

	case MULTIBOOT2_TAG_TYPE_MODULE:
	  {
	    const struct multiboot2_tag_module *mod_tag =
	      (const struct multiboot2_tag_module *)tag;

	    struct multiboot_raw_module * module =
	      (struct multiboot_raw_module *)phystokv(boot_info.mods_addr) +
	      boot_info.mods_count;

	    vm_offset_t addr;
	    vm_size_t mod_sz = (mod_tag->mod_end - mod_tag->mod_start);
	    if (! init_alloc_aligned(round_page(mod_sz), &addr))
	      panic(mb2_alloc_mem_failed);
	    memcpy((void*) phystokv(addr), (void*) phystokv(mod_tag->mod_start), mod_sz);
	    module->mod_start = addr;
	    module->mod_end = (addr + mod_sz);

	    size_t cl_sz = (mod_tag->size - offsetof(struct multiboot2_tag_module, cmdline));

	    if (! init_alloc_aligned(round_page(cl_sz), &addr))
	      panic(mb2_alloc_mem_failed);

	    memcpy((void*)phystokv(addr), &mod_tag->cmdline, cl_sz);
	    module->string = addr;

	    boot_info.flags |= MULTIBOOT_MODS;
	    boot_info.mods_count++;
	  }
	  break;

	case MULTIBOOT2_TAG_TYPE_FRAMEBUFFER:
	  {
	    const struct multiboot2_tag_framebuffer *fb_tag =
	      (const struct multiboot2_tag_framebuffer *)tag;

	    boot_info.fb_info.framebuffer_addr = fb_tag->common.framebuffer_addr;
	    boot_info.fb_info.framebuffer_pitch = fb_tag->common.framebuffer_pitch;
	    boot_info.fb_info.framebuffer_width = fb_tag->common.framebuffer_width;
	    boot_info.fb_info.framebuffer_height = fb_tag->common.framebuffer_height;
	    boot_info.fb_info.framebuffer_bpp = fb_tag->common.framebuffer_bpp;
	    /* framebuffer_type values are the same in mb1 and mb2. */
	    boot_info.fb_info.framebuffer_type = fb_tag->common.framebuffer_type;

	    boot_info.flags |= MULTIBOOT_FRAMEBUFFER;
	  }
	  break;

	default:
	  break;
	}

      offset += MULTIBOOT2_NEXT_TAG_OFFSET(tag->size);
    }

  if (boot_info.flags & MULTIBOOT_CMDLINE)
    kernel_cmdline = (char*)phystokv(boot_info.cmdline);

  mbinfo_register_boot_data(&boot_info);
}

#endif /* MACH_HYP */

/*
 * Basic PC VM initialization.
 * Turns on paging and changes the kernel segments to use high linear addresses.
 *
 * mb2_info is the multiboot2 information structure supplied by the
 * boot loader. If this is NULL then either multiboot1 or Xen boot is
 * in effect and the global 'boot_info' supplies the boot information
 * instead.
 */
static void
i386at_init(const struct multiboot2_raw_info *mb2_info)
{
	/*
	 * Initialize the PIC prior to any possible call to an spl.
	 */
#ifndef	MACH_HYP
# ifdef APIC
	picdisable();
# else
	picinit();
# endif
	acpi_initialise (mb2_info);
#else	/* MACH_HYP */
	hyp_intrinit();
#endif	/* MACH_HYP */

	/*
	 * Read memory map and load it into the physical page allocator.
	 */
#ifdef MACH_XEN
	biosmem_xen_bootstrap();
	kernel_cmdline = (char*) boot_info.cmd_line;
#else /* MACH_XEN */
	extern char _start[], _end[];

#if defined(__x86_64__) && NCPUS > 1
	/*
	 * The boot section lies in front of _start.  Later the other
	 * processors start with its code, and write page tables into it.
	 */
	extern char boot_start[];

	biosmem_register_boot_data((vm_offset_t) boot_start,
				   _kvtophys(&_start), FALSE);
#endif
	biosmem_register_boot_data(_kvtophys(&_start), _kvtophys(&_end), FALSE);

	if (mb2_info == NULL)
	  {
	    register_mb1_boot_data(&boot_info);
	    biosmem_mb1_bootstrap(&boot_info);
	    finalise_mb1_boot_info();
	  }
	else
	  {
	    register_mb2_boot_data(mb2_info);
	    biosmem_mb2_bootstrap(mb2_info);
	    finalise_mb2_boot_info(mb2_info);
	  }
#endif /* MACH_XEN */

	/*
	 *	Initialize kernel physical map, mapping the
	 *	region from loadpt to avail_start.
	 *	Kernel virtual address starts at VM_KERNEL_MIN_ADDRESS.
	 *	XXX make the BIOS page (page 0) read-only.
	 */
	pmap_bootstrap();

	/*
	 *	Load physical segments into the VM system.
	 *	The early allocation functions become unusable after
	 *	this point.
	 */
	biosmem_setup();

	pmap_make_temporary_mapping();
	pmap_set_page_dir();

#ifndef	MACH_HYP
	/* Turn paging on.
	 * Also set the WP bit so that on 486 or better processors
	 * page-level write protection works in kernel mode.
	 */
	set_cr0(get_cr0() & ~(CR0_CD | CR0_NW));
#if	MACH_LARGEPAGE && !PAE
	/* PSE first, the direct map page directory entries use large
	 * pages and would be read as page table pointers without it.
	 * PAE paging reads them as 2 MiB pages on its own.
	 */
	if (CPU_HAS_FEATURE(CPU_FEATURE_PSE))
		set_cr4(get_cr4() | CR4_PSE);
#endif	/* MACH_LARGEPAGE */
	set_cr0(get_cr0() | CR0_PG | CR0_WP);
	if (CPU_HAS_FEATURE(CPU_FEATURE_PGE))
		set_cr4(get_cr4() | CR4_PGE);
#endif	/* MACH_HYP */
	flush_instr_queue();
#ifdef	MACH_PV_PAGETABLES
	pmap_clear_bootstrap_pagetable((void *)boot_info.pt_base);
#endif	/* MACH_PV_PAGETABLES */

	/*
	 * Initialize and activate the real i386 protected-mode structures.
	 */
	gdt_init();
	idt_init();
#ifndef	MACH_HYP
	int_init();
#endif	/* MACH_HYP */
	ldt_init();
	ktss_init();

#ifndef MACH_XEN
	init_percpu(0);
#endif
#if NCPUS > 1
	/* Initialize SMP structures in the master processor */
	mp_desc_init(0);
#endif // NCPUS

	pmap_remove_temporary_mapping();

#ifdef	MACH_XEN
	hyp_p2m_init();
#endif	/* MACH_XEN */

	interrupt_stack_alloc();
	spl_init = 1;
}

/*
 *	C boot entrypoint - called by boot_entry in boothdr.S.
 *	Running in flat mode, but without paging yet.
 */
#ifdef MACH_XEN
void c_boot_entry(vm_offset_t bi)
#else
void c_boot_entry(vm_offset_t bi, uint32_t magic)
#endif
{
	const struct multiboot2_raw_info *mb2_info = NULL;

#if	ENABLE_IMMEDIATE_CONSOLE
	romputc = immc_romputc;
#endif	/* ENABLE_IMMEDIATE_CONSOLE */

#ifndef MACH_XEN
	if (magic == MULTIBOOT2_BOOTLOADER_MAGIC)
	  {
	    /* Mach exposes a copy of 'boot_info' via the "mbinfo"
	       device. A simple method of maintaining that interface
	       is to translate 'mb2_info' into 'boot_info' and capture
	       any multiboot2 specific information (eg. EFI)
	       separately. Thereafter 'mb2_info' can be
	       discarded. This translation cannot happen until after
	       memory bootstrapping which means that we cannot
	       immediately use 'boot_info'. */
	    mb2_info = (const struct multiboot2_raw_info *)phystokv(bi);
	  }
	else if (magic != MULTIBOOT_LOADER_MAGIC)
	  {
	    panic("Invalid multiboot magic ");
	  }
	else
#endif
	  /* Stash the boot_image_info pointer for the XEN and
	     multiboot1 cases. */
	  boot_info = *(typeof(boot_info)*)phystokv(bi);

	int cpu_type;

	/* Before we do _anything_ else, print the hello message.
	   If there are no initialized console devices yet,
	   it will be stored and printed at the first opportunity.  */
	printf("%s", version);
	printf("\n");

#ifdef MACH_XEN
	printf("Running on %s.\n", boot_info.magic);
	if (boot_info.flags & SIF_PRIVILEGED)
		printf("WARNING: Mach running as dom0, this is not really supported yet.\n");
#ifdef MACH_PSEUDO_PHYS
	mfn_list = (void*)boot_info.mfn_list;
#endif
#endif	/* MACH_XEN */

	cpu_type = discover_x86_cpu_type ();

	/*
	 * Do basic VM initialization
	 */
	i386at_init(mb2_info);

	/* 'boot_info' is finalised within i386at_init() and can now
	   be used whichever version of multiboot is in use. */
#if	MACH_KDB && !defined(MACH_XEN)
	/*
	 * Locate the kernel's symbol table, if the boot loader provided it.
	 */
	if ((boot_info.flags & MULTIBOOT_ELF_SHDR)
	    && boot_info.shdr_num)
	{
		elf_shdr_num = boot_info.shdr_num;
		elf_shdr_size = boot_info.shdr_size;
		elf_shdr_addr = (vm_offset_t)phystokv(boot_info.shdr_addr);
		elf_shdr_shndx = boot_info.shdr_strndx;

		printf("ELF section header table at %08" PRIxPTR "\n", elf_shdr_addr);

		/* Initialize the kernel debugger's kernel symbol table. */
		elf_db_sym_init(elf_shdr_num,elf_shdr_size,
				elf_shdr_addr, elf_shdr_shndx,
				"mach", NULL);
	}
#endif	/* MACH_KDB && !defined(MACH_XEN) */

	machine_slot[0].is_cpu = TRUE;
	machine_slot[0].cpu_subtype = CPU_SUBTYPE_AT386;

#if defined(__x86_64__) && !defined(USER32)
	machine_slot[0].cpu_type = CPU_TYPE_X86_64;
#else
	switch (cpu_type)
	  {
	  default:
	    printf("warning: unknown cpu type %d, assuming i386\n", cpu_type);
	  case 3:
	    machine_slot[0].cpu_type = CPU_TYPE_I386;
	    break;
	  case 4:
	    machine_slot[0].cpu_type = CPU_TYPE_I486;
	    break;
	  case 5:
	    machine_slot[0].cpu_type = CPU_TYPE_PENTIUM;
	    break;
	  case 6:
	  case 15:
	    machine_slot[0].cpu_type = CPU_TYPE_PENTIUMPRO;
	    break;
	  }
#endif

	/*
	 * Start the system.
	 */
	setup_main();

}

#include <mach/vm_prot.h>
#include <vm/pmap.h>
#include <mach/time_value.h>

vm_offset_t
timemmap(dev_t dev, vm_offset_t off, vm_prot_t prot)
{
	extern time_value_t *mtime;

	if (prot & VM_PROT_WRITE) return (-1);

	return (i386_btop(pmap_extract(pmap_kernel(), (vm_offset_t) mtime)));
}

void
startrtclock(void)
{
#ifdef APIC
	unmask_irq(timer_pin);
	calibrate_lapic_timer();
	if (cpu_number() != 0) {
		lapic_enable_timer();
	}
#else
	clkstart();
#ifndef MACH_HYP
	unmask_irq(0);
#endif
#endif
}

void
inittodr(void)
{
	time_value64_t	new_time;
	uint64_t	newsecs;

	(void) readtodc(&newsecs);
	new_time.seconds = newsecs;
	new_time.nanoseconds = 0;

	{
	    spl_t	s = splhigh();
	    time = new_time;
	    splx(s);
	}
}

void
resettodr(void)
{
	writetodc();
}

boolean_t
init_alloc_aligned(vm_size_t size, vm_offset_t *addrp)
{
	*addrp = biosmem_bootalloc(vm_page_atop(vm_page_round(size)));

	if (*addrp == 0)
		return FALSE;

	return TRUE;
}

/* Grab a physical page:
   the standard memory allocation mechanism
   during system initialization.  */
vm_offset_t
pmap_grab_page(void)
{
	vm_offset_t addr;
	if (!init_alloc_aligned(PAGE_SIZE, &addr))
		panic("Not enough memory to initialize Mach");
	return addr;
}
