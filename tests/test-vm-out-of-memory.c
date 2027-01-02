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

/* A task takes more memory than there is, while nobody can store a page.
   The kernel has to end it and give its memory to the others, who go on with
   all that is theirs.  One of them has nearly as much memory.

   In the second round two threads read a memory object all the time, as
   programs do with files.  Its pages can be evicted, but each is read again
   soon, and its memory manager gets the memory for that, as the driver of a
   disk does.  So there are always pages to evict, and never more free ones.  */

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

#define ROUNDS		2
#define KEPT_PAGES	4096
#define TAKEN_PAGES	4096
#define READ_PAGES	8192

#define OBJECT_INIT		2200
#define OBJECT_DATA_REQUEST	2203

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

static volatile unsigned long *kept;

static volatile unsigned long *
word_of_page (volatile unsigned long *region, vm_size_t page)
{
  return region + page * (vm_page_size / sizeof *region);
}

/* Return the data of the next item of a message, and step past it.  */
static void *
next_item (char **cursor)
{
  mach_msg_type_long_t *type = (mach_msg_type_long_t *) *cursor;
  boolean_t long_form = type->msgtl_header.msgt_longform;
  char *data = *cursor + (long_form ? sizeof *type : sizeof type->msgtl_header);
  vm_size_t bytes = long_form ? type->msgtl_size * type->msgtl_number
    : type->msgtl_header.msgt_size * type->msgtl_header.msgt_number;

  *cursor = data + ((bytes / 8 + sizeof (uintptr_t) - 1)
                    & ~(sizeof (uintptr_t) - 1));
  return data;
}

/* The memory manager of the object which is read.  */
static mach_port_t object;
static volatile unsigned int supplied;

static void
be_manager (void *arg)
{
  union
  {
    mach_msg_header_t header;
    char space[256];
  } message;
  mach_port_t control;
  vm_offset_t offset;
  vm_address_t data;
  char *cursor;

  KERNEL_CALL (thread_wire (host_priv (), mach_thread_self (), TRUE));

  for (;;)
    {
      KERNEL_CALL (mach_msg (&message.header, MACH_RCV_MSG, 0, sizeof message,
                             object, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
      cursor = message.space + sizeof message.header;
      control = *(mach_port_t *) next_item (&cursor);
      switch (message.header.msgh_id)
        {
        case OBJECT_INIT:
          KERNEL_CALL (memory_object_ready (control, TRUE,
                                            MEMORY_OBJECT_COPY_NONE));
          break;

        case OBJECT_DATA_REQUEST:
          offset = *(vm_offset_t *) next_item (&cursor);
          KERNEL_CALL (syscall_vm_allocate (mach_task_self (), &data,
                                            vm_page_size, TRUE));
          *(volatile unsigned long *) data = offset + 1;
          KERNEL_CALL (memory_object_data_supply (control, offset, data,
                                                  vm_page_size, TRUE,
                                                  VM_PROT_NONE, FALSE,
                                                  MACH_PORT_NULL));
          supplied++;
          break;
        }
    }
}

/* Read one half of the object, again and again.  */
static void
read_object (void *arg)
{
  volatile unsigned long *half = arg;
  /* One port for all the waits: msleep takes a new one each time.  */
  mach_port_t port = mach_reply_port ();
  vm_size_t page;

  for (;;)
    for (page = 0; page < READ_PAGES / 2; page++)
      {
        ASSERT (*word_of_page (half, page) % vm_page_size == 1,
                "a page of the object is wrong");
        if (page % 16 == 0)
          mach_msg (NULL, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, 0, port, 1,
                    MACH_PORT_NULL);
      }
}

static void
start_readers (void)
{
  mach_port_t self = mach_task_self ();
  vm_address_t address;

  KERNEL_CALL (mach_port_allocate (self, MACH_PORT_RIGHT_RECEIVE, &object));
  KERNEL_CALL (mach_port_insert_right (self, object, object,
                                       MACH_MSG_TYPE_MAKE_SEND));
  test_thread_start (self, be_manager, 0);
  KERNEL_CALL (vm_map (self, &address, READ_PAGES * vm_page_size, 0, TRUE,
                       object, 0, FALSE, VM_PROT_READ, VM_PROT_READ,
                       VM_INHERIT_NONE));
  test_thread_start (self, read_object, (void *) address);
  test_thread_start (self, read_object,
                     (void *) (address + READ_PAGES / 2 * vm_page_size));

  /* From now on a page is only supplied if it was evicted before.  */
  while (supplied < READ_PAGES)
    msleep (10);
}

static void
take_memory (void *arg)
{
  vm_address_t region;
  vm_size_t page;

  for (;;)
    {
      KERNEL_CALL (vm_allocate (mach_task_self (), &region,
                                TAKEN_PAGES * vm_page_size, TRUE));
      for (page = 0; page < TAKEN_PAGES; page++)
        *word_of_page ((volatile unsigned long *) region, page) = page + 1;
    }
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
    *word_of_page ((volatile unsigned long *) region, page) = page;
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

/* Return whether less memory is free than ever before, and keep that number
   in LOWEST.  An emulated machine takes a while to use up its memory; as long
   as it does so it is not stuck.  */
static bool
memory_shrinks (natural_t *lowest)
{
  natural_t now = free_pages ();

  if (now >= *lowest)
    return false;
  *lowest = now;
  return true;
}

/* Return whether TASK is there.  When it has gone, its port is dead, or it is
   no longer that of a task.  */
static bool
is_there (task_t task)
{
  struct task_basic_info info;
  mach_msg_type_number_t count = TASK_BASIC_INFO_COUNT;
  kern_return_t err;

  err = task_info (task, TASK_BASIC_INFO, (task_info_t) &info, &count);
  if (err == MACH_SEND_INVALID_DEST || err == KERN_INVALID_ARGUMENT)
    return false;
  ASSERT_RET (err, "task_info");
  return true;
}

/* Return whether TASK ends within SECONDS after it has used up the memory.  */
static bool
ends (task_t task, unsigned int seconds)
{
  natural_t lowest = ~0;
  unsigned int i;

  for (i = 0; i < seconds * 10; i++)
    {
      if (memory_shrinks (&lowest))
        i = 0;
      if (! is_there (task))
        return true;
      msleep (100);
    }
  return false;
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  vm_address_t region;
  natural_t before, part;
  vm_size_t page;
  task_t child, other;
  int i;

  /* The kernel ends no task without which the system cannot go on.  */
  KERNEL_CALL (task_set_essential (mach_task_self (), TRUE));

  KERNEL_CALL (vm_allocate (mach_task_self (), &region,
                            KEPT_PAGES * vm_page_size, TRUE));
  KERNEL_CALL (vm_inherit (mach_task_self (), region,
                           KEPT_PAGES * vm_page_size, VM_INHERIT_NONE));
  kept = (volatile unsigned long *) region;
  for (page = 0; page < KEPT_PAGES; page++)
    *word_of_page (kept, page) = ~page;

  before = free_pages ();
  part = before / 5 * 2;
  KERNEL_CALL (task_create (mach_task_self (), TRUE, &other));
  test_thread_start (other, have_pages, (void *) (uintptr_t) part);
  while (free_pages () > before - part)
    msleep (100);

  for (i = 1; i <= ROUNDS; i++)
    {
      if (i == 2)
        start_readers ();
      before = free_pages ();
      KERNEL_CALL (task_create (mach_task_self (), TRUE, &child));
      test_thread_start (child, take_memory, 0);
      ASSERT (ends (child, 30),
              "the task that took all the memory was not ended");
      ASSERT (is_there (other), "a task with less memory was ended");
      KERNEL_CALL (mach_port_deallocate (mach_task_self (), child));
      ASSERT (free_pages () > before / 2, "its memory has not come back");

      for (page = 0; page < KEPT_PAGES; page++)
        ASSERT (*word_of_page (kept, page) == ~page, "a page was lost");
      printf ("round %d: the task was ended, no page was lost\n", i);
    }

  printf ("%u pages of the object were read\n", supplied);
  ASSERT (supplied > READ_PAGES, "its pages were never evicted");
  return 0;
}
