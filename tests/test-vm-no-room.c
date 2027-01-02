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

/* While the default memory manager says that it has no room, the kernel must
   not hand it any page: the page would be lost.  Here the test is that
   manager.  A task takes as much memory as it can get, until the kernel ends
   it.  When the manager has room again, it is asked to store pages.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/mach_types.h>
#include <mach/message.h>
#include <mach/task_info.h>
#include <mach/vm_statistics.h>
#include <mach/vm_wire.h>

#include <gnumach.user.h>
#include <hurdkit.user.h>
#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

#define PAGER_CREATE	2250
#define TAKEN_PAGES	4096

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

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
        *(volatile unsigned long *) (region + page * vm_page_size) = page + 1;
    }
}

/* Return whether less memory is free than ever before, and keep that number
   in LOWEST.  An emulated machine takes a while to use up its memory; as long
   as it does so it is not stuck.  */
static bool
memory_shrinks (natural_t *lowest)
{
  vm_statistics_data_t stats;

  KERNEL_CALL (vm_statistics (mach_task_self (), &stats));
  if (stats.free_count >= *lowest)
    return false;
  *lowest = stats.free_count;
  return true;
}

/* Start a task that takes memory and wait until it has ended or a message for
   the MANAGER comes, up to SECONDS after the memory is used up.  Return the
   number of the message, or 0 if the task has ended, or -1 if nothing has
   happened.  */
static int
take_all_memory (mach_port_t manager, unsigned int seconds)
{
  union
  {
    mach_msg_header_t header;
    char space[1024];
  } message;
  struct task_basic_info info;
  mach_msg_type_number_t count;
  natural_t lowest = ~0;
  mach_msg_return_t mr;
  kern_return_t err;
  task_t child;
  unsigned int i;

  KERNEL_CALL (task_create (mach_task_self (), TRUE, &child));
  test_thread_start (child, take_memory, 0);

  for (i = 0; i < seconds * 10; i++)
    {
      mr = mach_msg (&message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                     sizeof message, manager, 100, MACH_PORT_NULL);
      if (mr != MACH_RCV_TIMED_OUT)
        {
          ASSERT_RET (mr, "receive for the memory manager");
          return message.header.msgh_id;
        }

      count = TASK_BASIC_INFO_COUNT;
      err = task_info (child, TASK_BASIC_INFO, (task_info_t) &info, &count);
      /* The port is gone, or it is no longer that of a task.  */
      if (err == MACH_SEND_INVALID_DEST || err == KERN_INVALID_ARGUMENT)
        return 0;
      ASSERT_RET (err, "task_info");

      if (memory_shrinks (&lowest))
        i = 0;
    }
  return -1;
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  mach_port_t manager, registered;
  int id;

  KERNEL_CALL (task_set_essential (mach_task_self (), TRUE));

  /* A memory manager must not wait for the memory which it is to free.  */
  KERNEL_CALL (thread_wire (host_priv (), mach_thread_self (), TRUE));
  KERNEL_CALL (vm_wire_all (host_priv (), mach_task_self (), VM_WIRE_ALL));

  KERNEL_CALL (mach_port_allocate (mach_task_self (),
                                   MACH_PORT_RIGHT_RECEIVE, &manager));
  registered = manager;
  KERNEL_CALL (vm_set_default_memory_manager (host_priv (), &registered));

  KERNEL_CALL (vm_default_memory_manager_room (host_priv (), FALSE));
  id = take_all_memory (manager, 80);
  printf ("without room: %s %d\n", id == 0 ? "the task was ended" :
          id < 0 ? "nothing happened" : "the kernel sent message", id);
  ASSERT (id == 0, "the kernel did not keep the pages, or did not end the task");

  KERNEL_CALL (vm_default_memory_manager_room (host_priv (), TRUE));
  id = take_all_memory (manager, 80);
  printf ("with room: %s %d\n", id == 0 ? "the task was ended" :
          id < 0 ? "nothing happened" : "the kernel sent message", id);
  ASSERT (id == PAGER_CREATE, "the memory manager was not used");
  return 0;
}
