/*
 * Mach Operating System
 * Copyright (c) 1991,1990,1989,1988,1987 Carnegie Mellon University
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
 *	File:	vm/vm_fault.h
 *
 *	Page fault handling module declarations.
 */

#ifndef	_VM_VM_FAULT_H_
#define _VM_VM_FAULT_H_

#include <mach/kern_return.h>
#include <mach/vm_prot.h>
#include <vm/vm_map.h>
#include <vm/vm_types.h>

/*
 *	Page fault handling based on vm_object only.
 */

typedef	kern_return_t	vm_fault_return_t;
#define VM_FAULT_SUCCESS		0
#define VM_FAULT_RETRY			1
#define VM_FAULT_INTERRUPTED		2
#define VM_FAULT_MEMORY_SHORTAGE 	3
#define VM_FAULT_FICTITIOUS_SHORTAGE 	4
#define VM_FAULT_MEMORY_ERROR		5

typedef void (*vm_fault_continuation_t)(kern_return_t);
#define vm_fault_no_continuation ((vm_fault_continuation_t)0)

/*
 *	State needed by vm_fault_continue to resume a fault whose kernel
 *	stack was discarded while blocked.  Allocated lazily (see
 *	vm/vm_fault.c) and hung off the current thread via a struct-tag
 *	pointer in kern/thread.h (forward declared there, defined here,
 *	to avoid an include cycle).  The struct is only ever touched by
 *	vm_fault.c.
 */
typedef struct vm_fault_state {
	struct vm_map *vmf_map;
	vm_offset_t vmf_vaddr;
	vm_prot_t vmf_fault_type;
	boolean_t vmf_change_wiring;
	vm_fault_continuation_t vmf_continuation;
	vm_map_version_t vmf_version;
	boolean_t vmf_wired;
	struct vm_object *vmf_object;
	vm_offset_t vmf_offset;
	vm_prot_t vmf_prot;

	boolean_t vmfp_backoff;
	struct vm_object *vmfp_object;
	vm_offset_t vmfp_offset;
	struct vm_page *vmfp_first_m;
	vm_prot_t vmfp_access;
} vm_fault_state_t;

extern boolean_t	software_reference_bits;

extern void vm_fault_init(void);
extern void vm_fault_state_release(struct thread *thread);
extern vm_fault_return_t vm_fault_page(vm_object_t, vm_offset_t, vm_prot_t,
				       boolean_t, boolean_t, vm_prot_t *,
				       vm_page_t *, vm_page_t *, boolean_t,
				       continuation_t);

extern void		vm_fault_cleanup(vm_object_t, vm_page_t);
/*
 *	Page fault handling based on vm_map (or entries therein)
 */

extern kern_return_t	vm_fault(vm_map_t, vm_offset_t, vm_prot_t, boolean_t,
				 boolean_t, vm_fault_continuation_t);
extern kern_return_t	vm_fault_wire(vm_map_t, vm_map_entry_t);
extern void		vm_fault_unwire(vm_map_t, vm_map_entry_t);

/* Copy pages from one object to another.  */
extern kern_return_t	vm_fault_copy(vm_object_t, vm_offset_t, vm_size_t *,
				      vm_object_t, vm_offset_t, vm_map_t,
				      vm_map_version_t *);

kern_return_t vm_fault_wire_fast(
	vm_map_t	map,
	vm_offset_t	va,
	vm_map_entry_t	entry);

#endif	/* _VM_VM_FAULT_H_ */
