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

/* vm_copy into memory which is shared between tasks, as a memory object mapped
   by several is, copies with the map unlocked.  Another thread changes the map
   all the time meanwhile.  The destination ends where nothing is mapped, so
   the kernel must not look for more of it when the copy is done.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/mach_types.h>
#include <mach/processor_info.h>
#include <mach_host.user.h>
#include <mach.user.h>
#include <mach_port.user.h>

#define PAGES	8
#define ROUNDS	2000

/* Taken once: threads which ask for it in a loop can stop the kernel.  */
static mach_port_t self_task;
static vm_address_t scratch;
static volatile int done;
static volatile unsigned long changes;

/* Takes the map's lock for writing again and again, changing nothing.  */
static void changer(void *arg)
{
  (void)arg;
  while (!done) {
    int err = vm_inherit(self_task, scratch, vm_page_size, VM_INHERIT_COPY);
    ASSERT_RET(err, "vm_inherit");
    changes++;
  }
  while (1)
    msleep(1000);
}

static void check_gap(vm_address_t gap)
{
  vm_address_t address = gap;
  vm_size_t size;
  vm_prot_t protection, max_protection;
  vm_inherit_t inheritance;
  boolean_t shared;
  mach_port_t name = MACH_PORT_NULL;
  vm_offset_t offset;
  int err;

  err = vm_region(self_task, &address, &size, &protection, &max_protection,
                  &inheritance, &shared, &name, &offset);
  if (err == KERN_NO_SPACE)
    return;
  ASSERT_RET(err, "vm_region");
  if (name != MACH_PORT_NULL)
    mach_port_deallocate(self_task, name);
  ASSERT(address > gap, "the page after the destination is mapped");
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  host_basic_info_data_t hbi;
  mach_msg_type_number_t count = HOST_BASIC_INFO_COUNT;
  vm_address_t source = 0, destination = 0;
  mach_port_t child;
  int err, round, page;

  self_task = mach_task_self();

  err = host_info(mach_host_self(), HOST_BASIC_INFO,
                  (host_info_t)&hbi, &count);
  ASSERT_RET(err, "host_info");
  if (hbi.avail_cpus < 2) {
    printf("one processor only, nothing to race with\n");
    return 0;
  }

  err = vm_allocate(self_task, &source, PAGES * vm_page_size, TRUE);
  ASSERT_RET(err, "vm_allocate source");
  err = vm_allocate(self_task, &scratch, vm_page_size, TRUE);
  ASSERT_RET(err, "vm_allocate scratch");

  /* One page more than the destination, which is given back below. */
  err = vm_allocate(self_task, &destination, (PAGES + 1) * vm_page_size, TRUE);
  ASSERT_RET(err, "vm_allocate destination");
  err = vm_inherit(self_task, destination, PAGES * vm_page_size,
                   VM_INHERIT_SHARE);
  ASSERT_RET(err, "vm_inherit share");

  /* A task created from this one leaves the destination marked as shared. */
  err = task_create(self_task, TRUE, &child);
  ASSERT_RET(err, "task_create");
  err = task_terminate(child);
  ASSERT_RET(err, "task_terminate");

  test_thread_start(self_task, changer, 0);
  while (changes == 0)
    msleep(1);

  err = vm_deallocate(self_task, destination + PAGES * vm_page_size,
                      vm_page_size);
  ASSERT_RET(err, "vm_deallocate the page after");
  check_gap(destination + PAGES * vm_page_size);

  for (round = 1; round <= ROUNDS; round++) {
    for (page = 0; page < PAGES; page++)
      *(volatile int *)(source + page * vm_page_size) = round + page;
    err = vm_copy(self_task, source, PAGES * vm_page_size, destination);
    ASSERT_RET(err, "vm_copy");
    for (page = 0; page < PAGES; page++)
      ASSERT(*(volatile int *)(destination + page * vm_page_size)
             == round + page, "the copy is not what was copied");
  }
  done = 1;
  check_gap(destination + PAGES * vm_page_size);
  printf("%d copies, %lu changes of the map beside them\n", ROUNDS, changes);
  return 0;
}
