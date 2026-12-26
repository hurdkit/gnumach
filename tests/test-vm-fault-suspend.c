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

/* While a page of a file is fetched for a private mapping, the kernel keeps a
   page in front of it, and whoever shares the mapping's object and needs the
   same page waits.  A thread which is suspended in the meantime must not keep
   it: the thread which would resume it may be one of those who wait.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/mach_types.h>
#include <mach/memory_object.h>
#include <mach/message.h>
#include <mach/thread_info.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

#define OBJECT_INIT		2200
#define OBJECT_DATA_REQUEST	2203

/* The pager answers the request for the first page when it is told to.  */
#define PAGES	2

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

static mach_port_t object;
static vm_address_t region;
static volatile int requests[PAGES];
static volatile mach_port_t held_control;

struct reader
{
  volatile int value;
  volatile int done;
};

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

/* Give the kernel a page which begins with its number, counted from 1.  */
static void
supply (mach_port_t control, int page)
{
  vm_address_t address = 0;

  KERNEL_CALL (vm_allocate (mach_task_self (), &address, vm_page_size, TRUE));
  *(int *) address = page + 1;
  KERNEL_CALL (memory_object_data_supply (control, page * vm_page_size,
                                          address, vm_page_size, TRUE,
                                          VM_PROT_NONE, FALSE,
                                          MACH_PORT_NULL));
}

static void
pager (void *arg)
{
  union
  {
    mach_msg_header_t header;
    char space[256];
  } message;
  mach_port_t control;
  char *cursor;
  int page;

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
          page = *(vm_offset_t *) next_item (&cursor) / vm_page_size;
          requests[page]++;
          if (page == 0)
            held_control = control;
          else
            supply (control, page);
        }
      else
        FAILURE ("an unexpected message for the pager");
    }
}

static void
read_page (void *arg)
{
  struct reader *reader = arg;

  reader->value = *(volatile int *) region;
  reader->done = 1;
  thread_terminate (mach_thread_self ());
}

/* Wait until the pager has been asked for the first page, and THREAD waits for
   the answer.  */
static void
wait_until_faulting (thread_t thread)
{
  struct thread_basic_info info;
  mach_msg_type_number_t count;
  int i;

  for (i = 0; i < 100; i++)
    {
      msleep (50);
      count = THREAD_BASIC_INFO_COUNT;
      KERNEL_CALL (thread_info (thread, THREAD_BASIC_INFO,
                                (thread_info_t) &info, &count));
      if (requests[0] > 0 && info.run_state == TH_STATE_WAITING)
        return;
    }
  FAILURE ("the thread does not wait for the page");
}

static void
wait_until_done (struct reader *reader, const char *what)
{
  int i;

  for (i = 0; i < 100 && !reader->done; i++)
    msleep (50);
  ASSERT (reader->done, what);
  ASSERT (reader->value == 1, "wrong data");
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  static struct reader first, second;
  mach_port_t task = mach_task_self (), child;
  mach_msg_type_number_t count;
  vm_offset_t data;
  thread_t thread;

  KERNEL_CALL (mach_port_allocate (task, MACH_PORT_RIGHT_RECEIVE, &object));
  KERNEL_CALL (mach_port_insert_right (task, object, object,
                                       MACH_MSG_TYPE_MAKE_SEND));
  test_thread_start (task, pager, 0);
  KERNEL_CALL (vm_map (task, &region, PAGES * vm_page_size, 0, TRUE, object,
                       0, TRUE, VM_PROT_READ | VM_PROT_WRITE,
                       VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_COPY));
  KERNEL_CALL (task_create (task, TRUE, &child));

  thread = test_thread_start (task, read_page, &first);
  wait_until_faulting (thread);
  /* It begins again then, but does not ask the pager again.  */
  KERNEL_CALL (thread_abort (thread));
  wait_until_faulting (thread);
  KERNEL_CALL (thread_suspend (thread));
  supply (held_control, 0);

  test_thread_start (task, read_page, &second);
  wait_until_done (&second, "a suspended thread keeps a page from the others");
  ASSERT (!first.done, "a suspended thread runs");
  KERNEL_CALL (thread_resume (thread));
  wait_until_done (&first, "the resumed thread does not get the page");
  ASSERT (requests[0] == 1, "the pager was asked again");

  printf ("the others got the page\n");

  /* A page which is wired is waited for without a way to interrupt it.  The map
     is locked meanwhile, and the pager needs ours.  */
  KERNEL_CALL (vm_wire (host_priv (), child, region + vm_page_size,
                        vm_page_size, VM_PROT_READ));
  ASSERT (requests[1] == 1, "the pager was not asked once for the wired page");
  KERNEL_CALL (vm_read (child, region + vm_page_size, vm_page_size, &data,
                        &count));
  ASSERT (*(int *) data == 2, "wrong data in the wired page");
  return 0;
}
