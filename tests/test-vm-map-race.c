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
 * vm_protect, vm_inherit, vm_machine_attribute, vm_wire and vm_wire_all first
 * look through the map for projected buffers.  Other threads of the task can
 * change the map meanwhile, on other processors.  Make them do that, with a
 * map of a few thousand entries.  Nothing in the kernel makes a projected
 * buffer, so no call may find one.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/mach_types.h>
#include <mach/vm_attributes.h>
#include <mach/vm_prot.h>
#include <mach/vm_wire.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_host.user.h>

#define ENTRIES		4096	/* entries which stay */
#define CHANGERS	2
#define CALLERS		2
#define BATCH		64
#define RUN_MS		10000
#define PATIENCE_MS	30000
#define RW		(VM_PROT_READ | VM_PROT_WRITE)

/* 2 * ENTRIES pages, every other one of them free.  */
static vm_address_t base;
/* The task's own port, asked for once: the threads are to meet in the map,
   not in the calls which hand out the port.  */
static task_t self;
static volatile int go, stop;
static volatile int done[CHANGERS + CALLERS];
static volatile unsigned int changes[CHANGERS], calls[CALLERS];

static void finish(int thread)
{
  __sync_synchronize();
  done[thread] = 1;
  thread_terminate(mach_thread_self());
  FAILURE("thread_terminate");
}

/* Fill some of the free pages and free them again, on and on.  */
static void change_map(void *arg)
{
  int n = (uintptr_t)arg;
  unsigned int at = 0;
  vm_address_t addr[BATCH];
  int err;

  while (!go)
    msleep(1);
  while (!stop) {
    for (int i = 0; i < BATCH; i++) {
      /* The free pages of this thread, far from each other.  */
      at = (at + 997) % (ENTRIES / CHANGERS);
      addr[i] = base + (2 * (at * CHANGERS + n) + 1) * vm_page_size;
      err = syscall_vm_allocate(self, &addr[i], vm_page_size,
                                FALSE);
      ASSERT_RET(err, "vm_allocate");
    }
    for (int i = 0; i < BATCH; i++) {
      err = syscall_vm_deallocate(self, addr[i], vm_page_size);
      ASSERT_RET(err, "vm_deallocate");
    }
    changes[n] += 2 * BATCH;
  }
  finish(n);
}

/* CALL returned ERR: it must be OK, or ALSO.  */
static void expect(const char *call, int err, int ok, int also)
{
  if (err != ok && err != also) {
    printf("%s returned %s (0x%x)\n", call, e2s(err), err);
    FAILURE("a call returned what it must not");
  }
}

/* Call everything which looks for projected buffers.  */
static void call_on_map(void *arg)
{
  int n = (uintptr_t)arg;
  unsigned int random = n + 1;
  vm_machine_attribute_val_t value;
  int err;

  while (!go)
    msleep(1);
  for (unsigned int i = n; !stop; i++) {
    /* A start anywhere, so that the map's hint does not help.  */
    random = random * 1103515245 + 12345;
    vm_address_t start = base + (random >> 8) % ENTRIES * 2 * vm_page_size;
    vm_size_t size = base + 2 * ENTRIES * vm_page_size - start;

    switch (i % 5) {
    case 0:
      err = vm_protect(self, start, size, FALSE, RW);
      expect("vm_protect", err, KERN_SUCCESS, KERN_SUCCESS);
      break;
    case 1:
      err = vm_inherit(self, start, size, VM_INHERIT_COPY);
      expect("vm_inherit", err, KERN_SUCCESS, KERN_SUCCESS);
      break;
    case 2:
      value = MATTR_VAL_CACHE_FLUSH;
      err = vm_machine_attribute(self, start, size, MATTR_CACHE,
                                 &value);
      /* x86 has no such attributes.  */
      expect("vm_machine_attribute", err, KERN_INVALID_ADDRESS,
             KERN_INVALID_ADDRESS);
      break;
    case 3:
      err = vm_wire(host_priv(), self, start, size, VM_PROT_NONE);
      /* The range has holes.  */
      expect("vm_wire", err, KERN_SUCCESS, KERN_NO_SPACE);
      break;
    case 4:
      err = vm_wire_all(host_priv(), self, VM_WIRE_NONE);
      expect("vm_wire_all", err, KERN_SUCCESS, KERN_SUCCESS);
      break;
    }
    calls[n]++;
  }
  finish(CHANGERS + n);
}

/* All processors but the first are in a set of their own.  Move THREAD there,
   if there is another processor.  */
static bool use_other_processors(thread_t thread)
{
  processor_set_name_array_t psets = 0;
  mach_msg_type_number_t npsets = 0;
  mach_port_t assigned = MACH_PORT_NULL, control = MACH_PORT_NULL;
  host_basic_info_data_t info;
  mach_msg_type_number_t count = HOST_BASIC_INFO_COUNT;
  int err;

  err = host_info(mach_host_self(), HOST_BASIC_INFO, (host_info_t)&info,
                  &count);
  ASSERT_RET(err, "host_info");
  if (info.avail_cpus < 2)
    return false;
  err = task_get_assignment(self, &assigned);
  ASSERT_RET(err, "task_get_assignment");
  err = host_processor_sets(mach_host_self(), &psets, &npsets);
  ASSERT_RET(err, "host_processor_sets");
  for (mach_msg_type_number_t i = 0; i < npsets; i++) {
    if (psets[i] == assigned)
      continue;
    err = host_processor_set_priv(host_priv(), psets[i], &control);
    ASSERT_RET(err, "host_processor_set_priv");
    err = thread_assign(thread, control);
    ASSERT_RET(err, "thread_assign");
    return true;
  }
  return false;
}

/* The number of entries between base and base + 2 * ENTRIES pages.  */
static unsigned int count_entries(void)
{
  vm_address_t end = base + 2 * ENTRIES * vm_page_size;
  unsigned int n = 0;

  for (vm_address_t addr = base; addr < end; n++) {
    vm_size_t size;
    vm_prot_t protection, max_protection;
    vm_inherit_t inheritance;
    boolean_t shared;
    mach_port_t object;
    vm_offset_t offset;

    if (vm_region(self, &addr, &size, &protection, &max_protection,
                  &inheritance, &shared, &object, &offset) != KERN_SUCCESS
        || addr >= end)
      break;
    addr += size;
  }
  return n;
}

static bool all_done(void)
{
  for (int i = 0; i < CHANGERS + CALLERS; i++)
    if (!done[i])
      return false;
  return true;
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  bool parallel = false;
  unsigned int entries;
  int err, ms;

  self = mach_task_self();
  err = vm_allocate(self, &base, 2 * ENTRIES * vm_page_size, TRUE);
  ASSERT_RET(err, "vm_allocate");

  for (uintptr_t i = 0; i < CHANGERS; i++)
    parallel = use_other_processors(test_thread_start(self,
                                                      change_map, (void *)i));
  for (uintptr_t i = 0; i < CALLERS; i++) {
    thread_t thread = test_thread_start(self, call_on_map,
                                        (void *)i);
    /* One caller beside the changers, the others stay on the first one.  */
    if (i == 0)
      use_other_processors(thread);
  }

  for (int i = 0; i < ENTRIES; i++) {
    err = vm_deallocate(self, base + (2 * i + 1) * vm_page_size,
                        vm_page_size);
    ASSERT_RET(err, "vm_deallocate");
  }
  entries = count_entries();
  printf("vm map race: %u map entries, %s processors\n", entries,
         parallel ? "several" : "no other");
  ASSERT(entries == ENTRIES, "the map does not have its entries");

  go = 1;
  for (ms = 0; ms < RUN_MS; ms += 100)
    msleep(100);
  stop = 1;
  for (ms = 0; ms < PATIENCE_MS && !all_done(); ms += 100)
    msleep(100);
  ASSERT(all_done(), "a call did not return");

  printf("vm map race: %u calls, %u changes of the map\n",
         calls[0] + calls[1], changes[0] + changes[1]);
  ASSERT(calls[0] + calls[1] && changes[0] + changes[1], "nothing happened");
  return 0;
}
