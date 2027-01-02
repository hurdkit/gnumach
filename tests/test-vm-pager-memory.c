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

/* When memory is short, the kernel sends pages of a memory object which were
   written to its memory manager, and nobody gets a new page until enough
   others are free.  The memory manager may need one itself before it can free
   those which it was sent.  A file system, for example, allocates memory for
   the requests which it handles.

   Here the main thread writes to a memory object which is larger than the
   memory that is free.  The memory manager, another thread, keeps the pages
   which are sent to it until the main thread has to wait for memory.  Then it
   writes to a page of its own which it has not used before, and gives the
   others back.  There is no default memory manager.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/mach_types.h>
#include <mach/memory_object.h>
#include <mach/message.h>
#include <mach/vm_statistics.h>

#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

#define OBJECT_INIT		2200
#define OBJECT_DATA_REQUEST	2203
#define OBJECT_DATA_RETURN	2208

/* So many pages of memory are used.  An emulated machine would need minutes
   for all it has.  */
#define PAGES	32768

/* The kernel sends five pages and waits for 50 ms if they do not come back.
   So if the memory manager gets this many while nobody asks for one, the main
   thread is waiting.  */
#define WAITING	20

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

static mach_port_t object;
static vm_address_t own;
static vm_offset_t kept[PAGES];
static volatile unsigned int returned, needed;

/* Return the data of the next item of a message, or the address of the data if
   it is not in the message, and step past it.  */
static void *
next_item (char **cursor)
{
  mach_msg_type_long_t *type = (mach_msg_type_long_t *) *cursor;
  boolean_t long_form = type->msgtl_header.msgt_longform;
  char *data = *cursor + (long_form ? sizeof *type : sizeof type->msgtl_header);
  vm_size_t bytes = long_form ? type->msgtl_size * type->msgtl_number
    : type->msgtl_header.msgt_size * type->msgtl_header.msgt_number;

  bytes = type->msgtl_header.msgt_inline ? (bytes + 7) / 8 : sizeof (void *);
  *cursor = data + ((bytes + sizeof (uintptr_t) - 1)
                    & ~(sizeof (uintptr_t) - 1));
  return data;
}

static void
be_manager (void *arg)
{
  union
  {
    mach_msg_header_t header;
    char space[256];
  } message;
  unsigned int nr_kept = 0, in_a_row = 0;
  boolean_t keep = TRUE;
  mach_port_t control;
  vm_offset_t offset;
  char *cursor;

  for (;;)
    {
      KERNEL_CALL (mach_msg (&message.header, MACH_RCV_MSG, 0, sizeof message,
                             object, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
      cursor = message.space + sizeof message.header;
      control = *(mach_port_t *) next_item (&cursor);
      switch (message.header.msgh_id)
        {
        case OBJECT_INIT:
          KERNEL_CALL (memory_object_ready (control, FALSE,
                                            MEMORY_OBJECT_COPY_NONE));
          break;

        case OBJECT_DATA_REQUEST:
          offset = *(vm_offset_t *) next_item (&cursor);
          KERNEL_CALL (memory_object_data_unavailable (control, offset,
                                                       vm_page_size));
          keep = TRUE;
          in_a_row = 0;
          break;

        case OBJECT_DATA_RETURN:
          next_item (&cursor);
          kept[nr_kept++] = *(vm_offset_t *) next_item (&cursor);
          returned++;
          if (keep && ++in_a_row < WAITING)
            break;
          if (keep)
            *(volatile int *) (own + needed++ * vm_page_size) = 1;
          keep = FALSE;
          while (nr_kept > 0)
            KERNEL_CALL (syscall_vm_deallocate (mach_task_self (),
                                                kept[--nr_kept],
                                                vm_page_size));
          break;
        }
    }
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  mach_port_t self = mach_task_self ();
  vm_statistics_data_t stats;
  vm_address_t address;
  vm_size_t pages, i;

  /* Take away what is not needed.  */
  KERNEL_CALL (vm_statistics (self, &stats));
  if (stats.free_count > PAGES)
    {
      pages = stats.free_count - PAGES;
      KERNEL_CALL (vm_allocate (self, &address, pages * vm_page_size, TRUE));
      KERNEL_CALL (vm_wire (host_priv (), self, address, pages * vm_page_size,
                            VM_PROT_READ | VM_PROT_WRITE));
    }

  KERNEL_CALL (vm_statistics (self, &stats));
  pages = stats.free_count + stats.free_count / 2;
  KERNEL_CALL (vm_allocate (self, &own, PAGES * vm_page_size, TRUE));
  KERNEL_CALL (mach_port_allocate (self, MACH_PORT_RIGHT_RECEIVE, &object));
  KERNEL_CALL (mach_port_insert_right (self, object, object,
                                       MACH_MSG_TYPE_MAKE_SEND));
  test_thread_start (self, be_manager, 0);
  KERNEL_CALL (vm_map (self, &address, pages * vm_page_size, 0, TRUE, object,
                       0, FALSE, VM_PROT_READ | VM_PROT_WRITE,
                       VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE));

  for (i = 0; i < pages; i++)
    *(volatile int *) (address + i * vm_page_size) = 1;

  printf ("%lu pages were written with %lu free, the memory manager got %u of "
          "them and needed %u itself\n", (unsigned long) pages,
          (unsigned long) stats.free_count, returned, needed);
  ASSERT (needed > 0, "memory never got short");
  return 0;
}
