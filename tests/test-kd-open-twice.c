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

/*
 * The keyboard and the display are opened for the first time at the same
 * moment, on two processors.  Both set up the same controller, and only
 * one of them may poll for its answers.
 */

#include <testlib.h>
#include <syscalls.h>
#include <mach.user.h>
#include <mach_host.user.h>
#include <device.user.h>

static mach_port_t other_set;	/* the set with the other processors */
static volatile int ready, go, opened;

/* Return a set with processors other than the default one, if any.  */
static mach_port_t find_other_set(void)
{
  processor_set_name_t default_set;
  processor_set_name_array_t sets;
  mach_msg_type_number_t nsets;
  int err;

  err = processor_set_default(mach_host_self(), &default_set);
  ASSERT_RET(err, "processor_set_default");
  err = host_processor_sets(mach_host_self(), &sets, &nsets);
  ASSERT_RET(err, "host_processor_sets");

  for (mach_msg_type_number_t i = 0; i < nsets; i++)
    {
      processor_set_basic_info_data_t info;
      mach_msg_type_number_t count = PROCESSOR_SET_BASIC_INFO_COUNT;
      mach_port_t owner, set;

      if (sets[i] == default_set)
        continue;

      err = processor_set_info(sets[i], PROCESSOR_SET_BASIC_INFO, &owner,
                               (processor_set_info_t)&info, &count);
      ASSERT_RET(err, "processor_set_info");
      if (info.processor_count == 0)
        continue;

      err = host_processor_set_priv(host_priv(), sets[i], &set);
      ASSERT_RET(err, "host_processor_set_priv");
      return set;
    }

  return MACH_PORT_NULL;
}

static void opener(void *arg)
{
  mach_port_t device;
  int err;

  err = thread_assign(mach_thread_self(), other_set);
  ASSERT_RET(err, "thread_assign");

  ready = 1;
  while (!go)
    asm volatile("pause");

  err = device_open(device_priv(), 0, "kbd", &device);
  ASSERT_RET(err, "device_open kbd");
  opened = 1;
  thread_terminate(mach_thread_self());
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  mach_port_t device;
  int err;

  other_set = find_other_set();
  if (other_set == MACH_PORT_NULL)
    {
      printf("only one processor, nothing opens at the same time\n");
      return 0;
    }

  test_thread_start(mach_task_self(), opener, NULL);
  while (!ready)
    msleep(10);

  go = 1;
  err = device_open(device_priv(), 0, "kd", &device);
  ASSERT_RET(err, "device_open kd");

  for (int i = 0; !opened && i < 3000; i++)
    msleep(10);
  if (!opened)
    FAILURE("the keyboard was not opened");

  return 0;
}
