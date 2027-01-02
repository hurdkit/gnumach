/*
 *  Copyright (C) 2026 Free Software Foundation, Inc.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA 02111-1307, USA.
 */

/* Before shared memory is changed of which there is a copy, the kernel gives
   the old page to the copy.  While the default memory manager has no room, it
   must not get that page, even if it has other pages of the copy: it could not
   keep it, and the copy would show the change.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/mach_types.h>
#include <mach/memory_object.h>
#include <mach/message.h>
#include <mach/vm_statistics.h>
#include <mach/vm_wire.h>

#include <gnumach.user.h>
#include <hurdkit.user.h>
#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

#define OBJECT_DATA_REQUEST	2203
#define OBJECT_DATA_RETURN	2208
#define OBJECT_CREATE		2250
#define OBJECT_DATA_INITIALIZE	2251

#define PAGES			16

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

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

static mach_port_t manager, objects;
/* Pages which the manager was given, and those of them while it had no room;
   how many objects of the size of the copy it has.  */
static volatile unsigned int given, given_without_room, copies;
static volatile boolean_t room = TRUE;

/* Be the default memory manager.  No page which it was given is looked at
   again, but for those which it got without having room.  So it forgets them
   all, and says so when it is asked for one.  */
static void
be_manager (void *arg)
{
  union
  {
    mach_msg_header_t header;
    char space[256];
  } message;
  mach_port_t port;
  vm_offset_t offset;
  char *cursor;

  /* Whoever takes the pages must not wait for memory.  */
  KERNEL_CALL (thread_wire (host_priv (), mach_thread_self (), TRUE));

  for (;;)
    {
      KERNEL_CALL (mach_msg (&message.header, MACH_RCV_MSG, 0, sizeof message,
                             objects, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
      cursor = message.space + sizeof message.header;
      /* The port of a new object, or the control port of one.  */
      port = *(mach_port_t *) next_item (&cursor);
      switch (message.header.msgh_id)
        {
        case OBJECT_CREATE:
          KERNEL_CALL (mach_port_move_member (mach_task_self (), port,
                                              objects));
          copies += *(vm_size_t *) next_item (&cursor) == PAGES * vm_page_size;
          break;
        case OBJECT_DATA_INITIALIZE:
        case OBJECT_DATA_RETURN:
          next_item (&cursor);
          /* This is a trap: it needs no port for a reply.  */
          KERNEL_CALL (syscall_vm_deallocate (mach_task_self (),
                                              *(vm_offset_t *)
                                              next_item (&cursor),
                                              vm_page_size));
          given++;
          given_without_room += ! room;
          break;
        case OBJECT_DATA_REQUEST:
          offset = *(vm_offset_t *) next_item (&cursor);
          KERNEL_CALL (memory_object_data_unavailable (port, offset,
                                                       vm_page_size));
          break;
        }
    }
}

static volatile unsigned int *
page (vm_address_t region, vm_size_t n)
{
  return (volatile unsigned int *) (region + n * vm_page_size);
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  mach_port_t self = mach_task_self (), registered;
  mach_msg_type_number_t count;
  vm_statistics_data_t stats;
  vm_address_t memory, copy, taken;
  vm_size_t more, i;
  unsigned int changed = 0;
  task_t other;

  KERNEL_CALL (mach_port_allocate (self, MACH_PORT_RIGHT_PORT_SET, &objects));
  KERNEL_CALL (mach_port_allocate (self, MACH_PORT_RIGHT_RECEIVE, &manager));
  KERNEL_CALL (mach_port_move_member (self, manager, objects));
  test_thread_start (self, be_manager, 0);
  KERNEL_CALL (vm_wire_all (host_priv (), self, VM_WIRE_CURRENT));
  registered = manager;
  KERNEL_CALL (vm_set_default_memory_manager (host_priv (), &registered));

  /* Two tasks share some pages, which stay in memory.  There is a copy of
     them, and it has the old first page.  */
  KERNEL_CALL (vm_allocate (self, &memory, PAGES * vm_page_size, TRUE));
  KERNEL_CALL (vm_inherit (self, memory, PAGES * vm_page_size,
                           VM_INHERIT_SHARE));
  KERNEL_CALL (task_create (self, TRUE, &other));
  KERNEL_CALL (vm_wire (host_priv (), self, memory, PAGES * vm_page_size,
                        VM_PROT_READ | VM_PROT_WRITE));
  for (i = 0; i < PAGES; i++)
    *page (memory, i) = i + 1;
  KERNEL_CALL (vm_read (other, memory, PAGES * vm_page_size, &copy, &count));
  *page (memory, 0) = 100;

  /* Use up the memory, so that the manager gets this page of the copy.  The
     kernel expects no more use of a page when the next one is written right
     after it, and would evict only such pages.  So go from the last page to
     the first.  */
  KERNEL_CALL (vm_statistics (self, &stats));
  more = stats.free_count + stats.free_count / 8;
  KERNEL_CALL (vm_allocate (self, &taken, more * vm_page_size, TRUE));
  for (i = more; i > 0; i--)
    *page (taken, i - 1) = 1;
  KERNEL_CALL (vm_deallocate (self, taken, more * vm_page_size));
  ASSERT (copies > 0, "the memory manager has no page of the copy");

  /* From here on it must not get any.  It may still be at the last ones that
     were sent before.  */
  KERNEL_CALL (vm_default_memory_manager_room (host_priv (), FALSE));
  msleep (100);
  room = FALSE;
  for (i = 1; i < PAGES; i++)
    *page (memory, i) = 100 + i;
  for (i = 1; i < PAGES; i++)
    changed += *page (copy, i) != i + 1;

  printf ("copy-no-room: %u of %u pages of the copy have changed; the memory "
          "manager was given %u pages, %u of them without having room\n",
          changed, PAGES - 1, given, given_without_room);
  ASSERT (changed == 0, "what was written later is in the copy");
  ASSERT (given_without_room == 0, "the memory manager was given a page");
  return 0;
}
