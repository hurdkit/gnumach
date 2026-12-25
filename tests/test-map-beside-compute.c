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
 * One thread allocates and frees a page again and again, another one of the same
 * task computes on another processor.  Each change of the map interrupts the
 * second processor for a moment, but must not keep it there through later ones.
 *
 * So the second thread looks all the time at the number of pages which the first
 * one has done.  It may miss a few at a time, but not many.
 *
 * In every other second the first thread does not allocate.  If the second one
 * stands still in those, this has other reasons, such as a busy host of a virtual
 * machine, and as much is allowed in the others.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/std_types.h>
#include <mach/mach_types.h>

#include <mach.user.h>
#include <mach_host.user.h>

#define ROUNDS		3
#define FEW		3	/* so many pages may pass unseen at a time */
#define LIMIT		10	/* percent of them which may pass in longer stops */

static volatile uint32_t beat;		/* when the computing thread last ran */
static volatile uint32_t longest;	/* its longest standstill */
static volatile uint32_t stood;		/* all those of more than 1/8 ms */
static volatile uint32_t pages;		/* done by the other thread */
static volatile uint32_t missed;	/* those in stops with more than FEW */
static volatile uint32_t most;		/* in one stop */
static volatile int measure;
static uint32_t per_ms;

/* The time stamp counter, in units of 1024 cycles.  */
static uint32_t now(void)
{
  uint32_t low, high;

  __asm__ volatile("rdtsc" : "=a" (low), "=d" (high));
  return high << 22 | low >> 10;
}

static void compute(void *arg)
{
  uint32_t last = now(), last_pages = pages;

  while (1)
    {
      uint32_t t = now(), d = t - last, p = pages, passed = p - last_pages;

      last = t;
      last_pages = p;
      if (measure)
        {
          if (d > longest)
            longest = d;
          if (d > per_ms / 8)
            stood += d;
          if (passed > FEW)
            missed += passed;
          if (passed > most)
            most = passed;
        }
      beat = t;
    }
}

/* The set of the processors which are not in the default one.  */
static processor_set_t other_processors(void)
{
  processor_set_name_array_t psets = 0;
  mach_msg_type_number_t npsets = 0;
  mach_port_t assigned = MACH_PORT_NULL, control = MACH_PORT_NULL;
  int err = task_get_assignment(mach_task_self(), &assigned);

  ASSERT_RET(err, "task_get_assignment");
  err = host_processor_sets(mach_host_self(), &psets, &npsets);
  ASSERT_RET(err, "host_processor_sets");
  for (mach_msg_type_number_t i = 0; i < npsets; i++)
    {
      if (psets[i] == assigned)
        continue;
      err = host_processor_set_priv(host_priv(), psets[i], &control);
      ASSERT_RET(err, "host_processor_set_priv");
    }
  return control;
}

enum what { NOTHING, TOUCHED, BESIDE };

static const char *const names[] = {
  "no allocations", "a page which is used", "a page beside one in use",
};

/* The traps, since an RPC of these tests leaves a port behind.  */
static void map_once(enum what what, vm_address_t used)
{
  vm_address_t address = what == BESIDE ? used + vm_page_size : 0;
  int err = syscall_vm_allocate(mach_task_self(), &address, vm_page_size,
                                what != BESIDE);

  ASSERT_RET(err, "vm_allocate");
  if (what == TOUCHED)
    *(volatile int *)address = 1;
  err = syscall_vm_deallocate(mach_task_self(), address, vm_page_size);
  ASSERT_RET(err, "vm_deallocate");
}

/* For a second.  Returns how many percent of it the other thread missed.  */
static uint32_t one_second(enum what what, vm_address_t used)
{
  uint32_t start = now(), first = pages, n, behind, percent;

  longest = stood = missed = most = 0;
  measure = 1;
  while (now() - start < 1000 * per_ms)
    if (what != NOTHING)
      {
        map_once(what, used);
        pages++;
      }
  n = pages - first;
  /* It may be standing still just now.  Then let it count that, too.  */
  behind = now();
  while ((int32_t)(beat - behind) <= 0)
    ;
  measure = 0;
  percent = what == NOTHING ? stood / per_ms / 10 : missed / (n / 100 + 1);
  printf("%s: %d times, stood still for %d ms, longest %d us, missed %d, at most %d at a time\n",
         names[what], n, stood / per_ms, longest * 1000 / per_ms, missed, most);
  return percent;
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  processor_set_t others = other_processors();
  uint32_t start, lost = 0, lost_anyway = 0;
  vm_address_t used = 0;
  thread_t thread;
  int err;

  if (others == MACH_PORT_NULL)
    {
      printf("only one processor, nothing to test\n");
      return 0;
    }

  start = now();
  msleep(1000);
  per_ms = (now() - start) / 1000;

  thread = test_thread_start(mach_task_self(), compute, 0);
  err = thread_assign(thread, others);
  ASSERT_RET(err, "thread_assign");
  msleep(200);

  /* The page behind this one is free again.  Allocated anew it belongs to the same
     object, and the kernel removes it from the pmap although nobody used it.  */
  err = vm_allocate(mach_task_self(), &used, 2 * vm_page_size, TRUE);
  ASSERT_RET(err, "vm_allocate");
  *(volatile int *)used = 1;
  err = vm_deallocate(mach_task_self(), used + vm_page_size, vm_page_size);
  ASSERT_RET(err, "vm_deallocate");

  for (int i = 0; i < ROUNDS; i++)
    {
      lost_anyway += one_second(NOTHING, used);
      lost += one_second(TOUCHED, used);
      lost_anyway += one_second(NOTHING, used);
      lost += one_second(BESIDE, used);
    }
  printf("missed: %d percent, without allocations %d percent of the time\n",
         lost / (2 * ROUNDS), lost_anyway / (2 * ROUNDS));
  ASSERT(lost < lost_anyway + LIMIT * 2 * ROUNDS, "a thread was kept from running");
  return 0;
}
