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

/* One processor lists the tasks of a processor set while tasks of the same
   set go away on another.  A task whose last user is just giving it up may
   still get into the list: it must then stay until the list is done with it.
   Where it is freed at once, the kernel stops in a page fault soon.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/mach_types.h>

#include <mach.user.h>
#include <mach_host.user.h>

#define LISTS	5000
/* This many tasks stay all the time, which makes the lists long: the longer
   the kernel goes through one, the more tasks go away meanwhile.  */
#define STAYING	200

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

static mach_port_t set;
/* How many lists had a task without a port, which was going away.  */
static volatile unsigned int met;
static volatile int finished;

/* List the tasks of the set, and return their number.  */
static unsigned int
list_tasks (void)
{
  mach_port_t self = mach_task_self ();
  mach_msg_type_number_t count = 0, i;
  task_array_t tasks = 0;
  int dying = 0;

  KERNEL_CALL (processor_set_tasks (set, &tasks, &count));
  /* The rights are kept: giving them back would need the right names, also
     for tasks whose ports die on the way, and that is not tested here.  */
  for (i = 0; i < count; i++)
    if (!MACH_PORT_VALID (tasks[i]))
      dying = 1;
  KERNEL_CALL (syscall_vm_deallocate (self, (vm_offset_t) tasks,
                                      count * sizeof *tasks));
  met += dying;
  return count;
}

static void
lister (void *arg)
{
  int i;

  for (i = 0; i < LISTS; i++)
    list_tasks ();
  finished = 1;
  thread_terminate (mach_thread_self ());
  FAILURE ("thread_terminate");
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  mach_port_t self = mach_task_self (), name, task;
  unsigned int before, after, made = 0;
  int i;

  KERNEL_CALL (processor_set_default (mach_host_self (), &name));
  KERNEL_CALL (host_processor_set_priv (host_priv (), name, &set));
  for (i = 0; i < STAYING; i++)
    KERNEL_CALL (syscall_task_create (self, FALSE, &task));
  before = list_tasks ();

  test_thread_start (self, lister, 0);
  while (!finished)
    {
      KERNEL_CALL (syscall_task_create (self, FALSE, &task));
      KERNEL_CALL (syscall_task_terminate (task));
      KERNEL_CALL (syscall_mach_port_deallocate (self, task));
      made++;
    }

  after = list_tasks ();
  printf ("%u tasks made meanwhile, %u of %u lists had one going away\n",
          made, met, LISTS);
  printf ("%u tasks before, %u after\n", before, after);
  ASSERT (after == before, "the number of tasks changed");
  return 0;
}
