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

/* A pager goes away while changed pages of its object are still in memory.
   When memory runs short the kernel comes to these pages, and there is nobody
   to send them to.  It has to drop them, and to tell whoever needs one of
   them later that it is lost.  The same goes for ordinary memory when the
   default memory manager destroys the object that the kernel has made for it:
   the lost pages must not come back as empty ones.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/mach_types.h>
#include <mach/memory_object.h>
#include <mach/message.h>
#include <mach/thread_info.h>
#include <mach/vm_wire.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

#define OBJECT_INIT		2200
#define OBJECT_DATA_REQUEST	2203
#define OBJECT_DATA_RETURN	2208
#define MANAGER_CREATE		2250

#ifndef GSYNC_TIMED
# define GSYNC_TIMED		0x04
#endif

#define PAGES	64
/* The memory is used up in pieces of this many pages.  */
#define PIECE	256

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

static mach_port_t object;
/* A mapping of the object above, and ordinary memory.  */
static vm_address_t region, memory;
static mach_port_t main_thread;
/* When memory is so short that everybody who needs some has to wait, the kernel
   treats the pages of a pager in a different way.  So the region is wired until
   then, and the memory which is used up is given back slowly.  */
static volatile int wired;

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

/* How many of the PAGES pages from ADDRESS on are in memory?  */
static int
resident (vm_address_t address)
{
  rpc_phys_addr_t space[PAGES], *pages = space;
  mach_msg_type_number_t count = PAGES;
  int i, n = 0;

  KERNEL_CALL (vm_pages_phys (host_priv (), mach_task_self (), address,
                              PAGES * vm_page_size, &pages, &count));
  ASSERT (pages == space && count == PAGES, "the pages came elsewhere");
  for (i = 0; i < PAGES; i++)
    n += pages[i] != 0;
  return n;
}

/* Nothing else in this program waits without a way to be interrupted.  */
static int
waits_for_memory (thread_t thread)
{
  struct thread_basic_info info;
  mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;

  KERNEL_CALL (thread_info (thread, THREAD_BASIC_INFO, (thread_info_t) &info,
                            &count));
  return info.run_state == TH_STATE_UNINTERRUPTIBLE;
}

/* Be the pager of the region, and the default memory manager, which gets the
   pages of the memory that is used up.  Nobody needs those again, so throw them
   away.  Destroy the object of MEMORY, which is the only one of its size.
   PORTS has the ports of both, and the objects for the memory used up.  */
static void
serve (void *arg)
{
  mach_port_t ports = *(mach_port_t *) arg, port;
  union
  {
    mach_msg_header_t header;
    char space[256];
  } message;
  char *cursor;

  /* Whoever takes the pages must not wait for memory.  */
  KERNEL_CALL (thread_wire (host_priv (), mach_thread_self (), TRUE));

  while (1)
    {
      KERNEL_CALL (mach_msg (&message.header, MACH_RCV_MSG, 0, sizeof message,
                             ports, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
      cursor = message.space + sizeof message.header;
      port = *(mach_port_t *) next_item (&cursor);
      switch (message.header.msgh_id)
        {
        case OBJECT_INIT:
          KERNEL_CALL (memory_object_ready (port, FALSE,
                                            MEMORY_OBJECT_COPY_NONE));
          break;
        case OBJECT_DATA_REQUEST:
          KERNEL_CALL (memory_object_data_unavailable
                       (port, *(vm_offset_t *) next_item (&cursor),
                        vm_page_size));
          break;
        case MANAGER_CREATE:
          if (*(vm_size_t *) next_item (&cursor) == PAGES * vm_page_size)
            KERNEL_CALL (mach_port_mod_refs (mach_task_self (), port,
                                             MACH_PORT_RIGHT_RECEIVE, -1));
          else
            KERNEL_CALL (mach_port_move_member (mach_task_self (), port,
                                                ports));
          break;
        case OBJECT_DATA_RETURN:
          if (wired && waits_for_memory (main_thread))
            {
              KERNEL_CALL (vm_wire (host_priv (), mach_task_self (), region,
                                    PAGES * vm_page_size, VM_PROT_NONE));
              wired = 0;
            }
          else if (wired)
            msleep (20);
          next_item (&cursor);
          KERNEL_CALL (vm_deallocate (mach_task_self (),
                                      *(vm_offset_t *) next_item (&cursor),
                                      vm_page_size));
          break;
        }
    }
}

/* Take some more memory and keep it.  The kernel expects no more use of a page
   when the next one is written right after it, and would evict only such pages.
   So go from the last page to the first.  */
static void
take_memory (void)
{
  vm_address_t address = 0;
  int i;

  KERNEL_CALL (vm_allocate (mach_task_self (), &address, PIECE * vm_page_size,
                            TRUE));
  for (i = PIECE - 1; i >= 0; i--)
    *(volatile int *) (address + i * vm_page_size) = 1;
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  mach_port_t task = mach_task_self (), manager, registered, ports;
  mach_msg_type_number_t count;
  vm_offset_t data;
  kern_return_t kr;
  int i;

  KERNEL_CALL (mach_port_allocate (task, MACH_PORT_RIGHT_PORT_SET, &ports));
  KERNEL_CALL (mach_port_allocate (task, MACH_PORT_RIGHT_RECEIVE, &manager));
  KERNEL_CALL (mach_port_move_member (task, manager, ports));
  KERNEL_CALL (mach_port_allocate (task, MACH_PORT_RIGHT_RECEIVE, &object));
  KERNEL_CALL (mach_port_insert_right (task, object, object,
                                       MACH_MSG_TYPE_MAKE_SEND));
  KERNEL_CALL (mach_port_move_member (task, object, ports));

  /* The program has to stay in memory: its pages would be thrown away, too.  */
  test_thread_start (task, serve, &ports);
  KERNEL_CALL (vm_wire_all (host_priv (), task, VM_WIRE_CURRENT));
  registered = manager;
  KERNEL_CALL (vm_set_default_memory_manager (host_priv (), &registered));

  KERNEL_CALL (vm_map (task, &region, PAGES * vm_page_size, 0, TRUE, object,
                       0, FALSE, VM_PROT_READ | VM_PROT_WRITE,
                       VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE));
  /* The inheritance keeps the kernel from making one object of this memory and
     what is allocated next to it.  */
  KERNEL_CALL (vm_map (task, &memory, PAGES * vm_page_size, 0, TRUE,
                       MACH_PORT_NULL, 0, FALSE, VM_PROT_READ | VM_PROT_WRITE,
                       VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE));
  for (i = 0; i < PAGES; i++)
    {
      *(volatile int *) (region + i * vm_page_size) = i + 1;
      *(volatile int *) (memory + i * vm_page_size) = i + 1;
    }

  KERNEL_CALL (vm_wire (host_priv (), task, region, PAGES * vm_page_size,
                        VM_PROT_READ | VM_PROT_WRITE));
  main_thread = mach_thread_self ();
  wired = 1;

  KERNEL_CALL (mach_port_mod_refs (task, object, MACH_PORT_RIGHT_RECEIVE,
                                   -1));
  ASSERT (resident (region) == PAGES, "pages went away with the pager");
  for (i = 0; i < PAGES; i++)
    ASSERT (*(volatile int *) (region + i * vm_page_size) == i + 1,
            "a page changed when the pager went away");

  while (resident (region) > 0 || resident (memory) > 0)
    take_memory ();
  ASSERT (!wired, "memory never got short");

  for (i = 0; i < PAGES; i++)
    ASSERT (vm_read (task, region + i * vm_page_size, vm_page_size, &data,
                     &count) == KERN_MEMORY_ERROR,
            "a lost page can be read");
  /* This reads a word, and waits for a moment if it is 0.  */
  for (i = 0; i < PAGES; i++)
    {
      kr = gsync_wait (task, memory + i * vm_page_size, 0, 0, 1, GSYNC_TIMED);
      ASSERT (kr != KERN_TIMEDOUT, "a lost page of memory came back empty");
      ASSERT (kr == KERN_INVALID_ADDRESS, "a lost page of memory can be read");
    }
  KERNEL_CALL (vm_deallocate (task, region, PAGES * vm_page_size));
  KERNEL_CALL (vm_deallocate (task, memory, PAGES * vm_page_size));
  printf ("2 * %d pages without a pager dropped\n", PAGES);
  return 0;
}
