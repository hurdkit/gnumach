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

/* When memory is short, the pageout daemon walks through its queues of pages,
   while a thread on another processor uses the same pages.  The daemon changes
   the flags which tell the queue of a page, the thread the one which tells
   that the page is busy, and each holds another lock.  No change must get
   lost: otherwise an assertion about the queues fails, or a page stays busy
   and whoever needs it waits forever.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/mach_types.h>
#include <mach/memory_object.h>
#include <mach/message.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_port.user.h>

#define OBJECT_INIT		2200
#define OBJECT_DATA_REQUEST	2203

/* As many as the kernel takes from one message at a time.  The pageout daemon
   takes a few, and looks for more at once as long as it finds some.  */
#define PAGES	64
/* Memory is used up in steps of this many pages.  */
#define STEP	64
/* In tenths of a second: for how long the pages are used, and how long it may
   take until the user of the pages is one step further.  */
#define DURATION	200
#define STILL		100

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

static mach_port_t object, control;
static vm_address_t region;
/* How often the pager was asked, and how far the user of the pages is.  */
static volatile unsigned int fetches, steps;
/* The pageout daemon has begun to take the pages away.  */
static volatile int taken;

/* Return the data of the next item of a message and step past it.  */
static void *
next_item (char **cursor)
{
  mach_msg_type_t *type = (mach_msg_type_t *) *cursor;
  char *data = *cursor + sizeof *type;
  vm_size_t bytes = (type->msgt_size * type->msgt_number + 7) / 8;

  *cursor = data + ((bytes + sizeof (uintptr_t) - 1)
                    & ~(sizeof (uintptr_t) - 1));
  return data;
}

/* Give the kernel each page it asks for.  */
static void
pager (void *arg)
{
  union
  {
    mach_msg_header_t header;
    char space[256];
  } message;
  vm_address_t page;
  vm_offset_t offset;
  char *cursor;

  while (1)
    {
      KERNEL_CALL (mach_msg (&message.header, MACH_RCV_MSG, 0, sizeof message,
                             object, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
      cursor = message.space + sizeof message.header;
      control = *(mach_port_t *) next_item (&cursor);
      if (message.header.msgh_id == OBJECT_INIT)
        KERNEL_CALL (memory_object_ready (control, FALSE,
                                          MEMORY_OBJECT_COPY_DELAY));
      else if (message.header.msgh_id == OBJECT_DATA_REQUEST)
        {
          offset = *(vm_offset_t *) next_item (&cursor);
          page = 0;
          KERNEL_CALL (syscall_vm_allocate (mach_task_self (), &page,
                                            vm_page_size, TRUE));
          *(volatile char *) page = 1;
          KERNEL_CALL (memory_object_data_supply (control, offset, page,
                                                  vm_page_size, TRUE,
                                                  VM_PROT_NONE, FALSE,
                                                  MACH_PORT_NULL));
          fetches++;
        }
      else
        FAILURE ("an unexpected message for the pager");
    }
}

/* Use up memory until the pageout daemon takes the pages of the object away.
   It has no other pages to take, since there is no default pager, and so it
   goes on as long as the test runs.  Then use the pages all the time.  */
static void
user (void *arg)
{
  struct
  {
    mach_msg_header_t header;
    mach_msg_type_long_t type;
    vm_address_t data;
  } message;
  vm_address_t memory;
  int i;

  while (fetches <= PAGES)
    {
      memory = 0;
      KERNEL_CALL (vm_allocate (mach_task_self (), &memory,
                                STEP * vm_page_size, TRUE));
      for (i = 0; i < STEP; i++)
        *(volatile char *) (memory + i * vm_page_size) = 1;
      for (i = 0; i < PAGES; i++)
        (void) *(volatile char *) (region + i * vm_page_size);
      steps++;
    }
  printf ("the pages are taken away after %u steps\n", steps);
  taken = 1;

  /* The kernel takes the pages of a message to this port as they are, and
     keeps them busy as long as it has the message.  It does not know the
     number of this one, so it throws it away.  */
  memset (&message, 0, sizeof message);
  message.header.msgh_bits = (MACH_MSGH_BITS_COMPLEX
                              | MACH_MSGH_BITS (MACH_MSG_TYPE_COPY_SEND, 0));
  message.header.msgh_size = sizeof message;
  message.header.msgh_remote_port = control;
  message.type.msgtl_header.msgt_longform = TRUE;
  message.type.msgtl_name = MACH_MSG_TYPE_BYTE;
  message.type.msgtl_size = 8;
  message.type.msgtl_number = PAGES * vm_page_size;
  message.data = region;
  while (1)
    {
      KERNEL_CALL (mach_msg (&message.header, MACH_SEND_MSG, sizeof message,
                             0, MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE,
                             MACH_PORT_NULL));
      steps++;
    }
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  mach_port_t task = mach_task_self ();
  unsigned int seen = 0;
  int still = 0, i = 0;

  KERNEL_CALL (mach_port_allocate (task, MACH_PORT_RIGHT_RECEIVE, &object));
  KERNEL_CALL (mach_port_insert_right (task, object, object,
                                       MACH_MSG_TYPE_MAKE_SEND));
  test_thread_start (task, pager, 0);
  KERNEL_CALL (vm_map (task, &region, PAGES * vm_page_size, 0, TRUE, object,
                       0, FALSE, VM_PROT_READ, VM_PROT_READ,
                       VM_INHERIT_NONE));
  test_thread_start (task, user, 0);

  while (i < DURATION)
    {
      msleep (100);
      i += taken;
      still = steps == seen ? still + 1 : 0;
      seen = steps;
      if (still == STILL)
        {
          printf ("%u steps, %u pages fetched\n", steps, fetches);
          FAILURE ("nobody gets the pages any more");
        }
    }
  printf ("%u steps, %u pages fetched\n", steps, fetches);
  return 0;
}
