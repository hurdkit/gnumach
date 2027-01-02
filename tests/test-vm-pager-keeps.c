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
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with the program ; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA 02111-1307, USA.
 */

/* A task writes to more memory than there is, and has to store that memory
   itself.  But it keeps every page that the kernel gives to it, so none gets
   free.  The kernel can tell only by the time that passes.  Then it has to end
   the task and give its memory to the others.

   Some threads of the task wait for a page of that memory all the time.  Each
   of them has a reference to it, but nobody shares it.  Another task has less
   memory, and must stay.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/mach_types.h>
#include <mach/memory_object.h>
#include <mach/message.h>
#include <mach/task_info.h>
#include <mach/vm_statistics.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

#define OBJECT_INIT		2200
#define OBJECT_DATA_REQUEST	2203

/* The kernel waits for 30 seconds.  */
#define SECONDS		45

/* The number of threads which wait for a page.  */
#define WAITERS		4

/* As long as a task uses up the memory, at least so many pages go in a second,
   and fewer later: a message to the task takes a bit of memory as well.  */
#define PAGES_PER_SECOND 1000

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

/* Return the data of the next item of a message, and step past it.  */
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

/* The size of the memory without the pages for which the threads wait.  */
static vm_size_t written_size;

/* Be the memory manager of the object with the port ARG, whose pages are zeros
   at first, and keep what the kernel gives back.  Do not supply the last pages
   at all.  */
static void
keep_pages (void *arg)
{
  mach_port_t object = (mach_port_t) (uintptr_t) arg, control;
  vm_offset_t offset;
  union
  {
    mach_msg_header_t header;
    char space[256];
  } message;
  char *cursor;

  for (;;)
    {
      KERNEL_CALL (mach_msg (&message.header, MACH_RCV_MSG, 0, sizeof message,
                             object, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
      cursor = message.space + sizeof message.header;
      control = *(mach_port_t *) next_item (&cursor);
      if (message.header.msgh_id == OBJECT_INIT)
        KERNEL_CALL (memory_object_ready (control, FALSE,
                                          MEMORY_OBJECT_COPY_NONE));
      else if (message.header.msgh_id == OBJECT_DATA_REQUEST)
        {
          offset = *(vm_offset_t *) next_item (&cursor);
          if (offset < written_size)
            KERNEL_CALL (memory_object_data_unavailable (control, offset,
                                                         vm_page_size));
        }
    }
}

/* Read the page at ARG, which does not come.  */
static void
wait_for_page (void *arg)
{
  (void) *(volatile unsigned long *) arg;
  FAILURE ("a page has come from nowhere");
}

/* Write to ARG pages of memory, and store them.  */
static void
write_pages (void *arg)
{
  mach_port_t self = mach_task_self (), object;
  vm_size_t pages = (uintptr_t) arg, page;
  vm_address_t region = 0;
  int i;

  written_size = pages * vm_page_size;
  KERNEL_CALL (mach_port_allocate (self, MACH_PORT_RIGHT_RECEIVE, &object));
  KERNEL_CALL (mach_port_insert_right (self, object, object,
                                       MACH_MSG_TYPE_MAKE_SEND));
  test_thread_start (self, keep_pages, (void *) (uintptr_t) object);
  KERNEL_CALL (vm_map (self, &region, (pages + WAITERS) * vm_page_size, 0,
                       TRUE, object, 0, FALSE, VM_PROT_READ | VM_PROT_WRITE,
                       VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE));
  for (i = 0; i < WAITERS; i++)
    test_thread_start (self, wait_for_page,
                       (void *) (region + (pages + i) * vm_page_size));
  for (page = 0; page < pages; page++)
    *(volatile unsigned long *) (region + page * vm_page_size) = page;
  FAILURE ("there was enough memory");
}

/* Take ARG pages of memory, and stay.  */
static void
have_pages (void *arg)
{
  vm_size_t pages = (uintptr_t) arg, page;
  vm_address_t region;

  KERNEL_CALL (vm_allocate (mach_task_self (), &region, pages * vm_page_size,
                            TRUE));
  for (page = 0; page < pages; page++)
    *(volatile unsigned long *) (region + page * vm_page_size) = page;
  for (;;)
    msleep (1000);
}

static natural_t
free_pages (void)
{
  vm_statistics_data_t stats;

  KERNEL_CALL (vm_statistics (mach_task_self (), &stats));
  return stats.free_count;
}

/* Return whether TASK is there.  When it has gone, its port is dead, or it is
   no longer that of a task.  */
static bool
is_there (task_t task)
{
  struct task_basic_info info;
  mach_msg_type_number_t count = TASK_BASIC_INFO_COUNT;

  return ! task_info (task, TASK_BASIC_INFO, (task_info_t) &info, &count);
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  natural_t before, last, now;
  unsigned int waited;
  task_t child, other;

  /* The kernel ends no task without which the system cannot go on.  */
  KERNEL_CALL (task_set_essential (mach_task_self (), TRUE));

  before = free_pages ();
  KERNEL_CALL (task_create (mach_task_self (), TRUE, &other));
  test_thread_start (other, have_pages, (void *) (uintptr_t) (before / 3));
  while (free_pages () > before - before / 3)
    msleep (100);

  KERNEL_CALL (task_create (mach_task_self (), TRUE, &child));
  test_thread_start (child, write_pages, (void *) (uintptr_t) (2 * before));

  last = before;
  for (waited = 0; waited < SECONDS; waited++)
    {
      now = free_pages ();
      if (now + PAGES_PER_SECOND < last)
        waited = 0;
      last = now;
      ASSERT (is_there (other), "a task with less memory was ended");
      if (! is_there (child))
        break;
      msleep (1000);
    }
  ASSERT (waited < SECONDS, "the task that keeps all the memory was not ended");
  printf ("the task was ended %u seconds after it had used up the memory\n",
          waited);

  /* Its memory comes back a moment after the task has gone.  */
  for (waited = 0; waited < SECONDS && free_pages () <= before / 2; waited++)
    msleep (1000);
  ASSERT (waited < SECONDS, "its memory has not come back");
  return 0;
}
