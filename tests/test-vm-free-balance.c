/*
 *  Copyright (C) 2026 Free Software Foundation
 *
 * This program is free software ; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY ; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with the program ; if not, write to the Free Software
 * Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
 */

/* Free a large block of memory while the page-out daemon moves pages from one
   segment of the memory to another.  The daemon prefers the pages of programs,
   and all of those belong to the block, which is locked.  It must not go
   through all of them again for every page of a file that it moves.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/mach_types.h>
#include <mach/memory_object.h>
#include <mach/message.h>
#include <mach/vm_statistics.h>

#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

#define OBJECT_INIT	2200

#define MIB		(1024UL * 1024)
#define PIECE		(256 * vm_page_size)
#define ROUNDS		3
/* So long may it take to free the block, in milliseconds.  */
#define LIMIT		10000

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

static unsigned long
uptime (void)
{
  time_value64_t time;

  KERNEL_CALL (host_get_uptime64 (mach_host_self (), &time));
  return time.seconds * 1000 + time.nanoseconds / 1000000;
}

static vm_size_t
free_memory (void)
{
  struct vm_statistics statistics;

  KERNEL_CALL (vm_statistics (mach_task_self (), &statistics));
  return statistics.free_count * vm_page_size;
}

/* Allocate memory and write to each of its pages.  */
static vm_address_t
allocate (vm_size_t size)
{
  vm_address_t address = 0;
  vm_offset_t offset;

  KERNEL_CALL (vm_allocate (mach_task_self (), &address, size, TRUE));
  for (offset = 0; offset < size; offset += vm_page_size)
    *(volatile char *) (address + offset) = 1;
  return address;
}

/* Map an object of this size which has no pages yet, and return the port to
   control it.  This task is its pager, but nothing touches the mapping, so the
   first message is the only one which has to be read.  */
static mach_port_t
make_file (vm_size_t size)
{
  mach_port_t task = mach_task_self (), object, control;
  vm_address_t address = 0;
  struct
  {
    mach_msg_header_t header;
    mach_msg_type_t type;
    mach_port_t control;
    char rest[512];
  } message;

  KERNEL_CALL (mach_port_allocate (task, MACH_PORT_RIGHT_RECEIVE, &object));
  KERNEL_CALL (mach_port_insert_right (task, object, object,
                                       MACH_MSG_TYPE_MAKE_SEND));
  KERNEL_CALL (vm_map (task, &address, size, 0, TRUE, object, 0, FALSE,
                       VM_PROT_READ, VM_PROT_READ, VM_INHERIT_NONE));
  KERNEL_CALL (mach_msg (&message.header, MACH_RCV_MSG, 0, sizeof message,
                         object, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
  ASSERT (message.header.msgh_id == OBJECT_INIT, "not the first message");
  control = message.control;
  KERNEL_CALL (memory_object_ready (control, FALSE, MEMORY_OBJECT_COPY_NONE));
  return control;
}

/* Give the object pages from offset START to END.  */
static void
supply (mach_port_t control, vm_offset_t start, vm_offset_t end)
{
  for (; start < end; start += PIECE)
    KERNEL_CALL (memory_object_data_supply (control, start, allocate (PIECE),
                                            PIECE, TRUE, VM_PROT_NONE, FALSE,
                                            MACH_PORT_NULL));
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  /* The block nearly fills the segment which is used first.  With the pages of
     the file it gets too full, but there is room in the others.  */
  vm_size_t piece = free_memory () / 20 / PIECE * PIECE;
  vm_size_t block = 9 * piece, file = 0;
  mach_port_t control = make_file (10 * piece);
  int round;

  for (round = 1; round <= ROUNDS; round++)
    {
      vm_address_t address = allocate (block);
      unsigned long start, took;

      /* The pages are freed right away when they are not mapped any more.  */
      KERNEL_CALL (vm_protect (mach_task_self (), address, block, FALSE,
                               VM_PROT_NONE));
      supply (control, file, file + 2 * piece);
      file += 2 * piece;

      start = uptime ();
      KERNEL_CALL (vm_deallocate (mach_task_self (), address, block));
      took = uptime () - start;
      printf ("vm-free-balance: %lu MiB freed in %lu ms, with %lu MiB of a"
              " file\n", (unsigned long) (block / MIB), took,
              (unsigned long) (file / MIB));
      ASSERT (took < LIMIT, "freeing memory takes far too long");
    }
  return 0;
}
