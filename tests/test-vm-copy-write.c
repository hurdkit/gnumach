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

/* Two tasks share a page.  A copy of it, taken from one task, must stay as it
   is when the page changes, also if the copy was made while the page was just
   being mapped for writing in the other task.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/std_types.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_host.user.h>

#define SECONDS	20
#define TRIALS	50

/* How the page is mapped for writing.  */
enum { FAULT, VM_WIRE, WAYS };
static const char *const names[WAYS] = { "page fault", "vm_wire" };

static vm_offset_t memory;
static unsigned int words;
static volatile unsigned int delay, wanted, begun, copied, written;

static void
spin (unsigned int n)
{
  for (; n > 0; n--)
    asm volatile ("rep; nop");
}

static void
wait_for (volatile unsigned int *what, unsigned int round)
{
  while (*what != round)
    spin (1);
}

static void
fill (vm_offset_t address, unsigned int value)
{
  unsigned int i;

  for (i = 0; i < words; i++)
    ((volatile unsigned int *) address)[i] = value;
}

static void
writer (void *arg)
{
  unsigned int round;

  for (round = 1;; round++)
    {
      wait_for (&wanted, round);
      spin (delay);
      if (round % WAYS == FAULT)
        *(volatile unsigned int *) memory = 2 * round;
      else
        ASSERT_RET (vm_wire (host_priv (), mach_task_self (), memory,
                             vm_page_size, VM_PROT_READ | VM_PROT_WRITE),
                    "vm_wire");
      begun = round;

      wait_for (&copied, round);
      fill (memory, 2 * round + 1);
      if (round % WAYS == VM_WIRE)
        ASSERT_RET (vm_wire (host_priv (), mach_task_self (), memory,
                             vm_page_size, VM_PROT_NONE), "vm_wire");
      written = round;
    }
}

static vm_offset_t
copy_from (task_t task)
{
  mach_msg_type_number_t count;
  vm_offset_t data;

  ASSERT_RET (vm_read (task, memory, vm_page_size, &data, &count), "vm_read");
  return data;
}

static void
deallocate (vm_offset_t address)
{
  ASSERT_RET (vm_deallocate (mach_task_self (), address, vm_page_size),
              "vm_deallocate");
}

static unsigned int
seconds (void)
{
  time_value64_t t;

  ASSERT_RET (host_get_uptime64 (mach_host_self (), &t), "host_get_uptime64");
  return t.seconds;
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  unsigned int start, round, i, spins, way, least[WAYS] = { 0, }, seed = 1;
  unsigned int copies[WAYS] = { 0, }, wrong[WAYS] = { 0, }, sum = 0;
  vm_offset_t copy, before;
  task_t other;

  words = vm_page_size / sizeof (unsigned int);
  ASSERT_RET (vm_allocate (mach_task_self (), &memory, vm_page_size, TRUE),
              "vm_allocate");
  ASSERT_RET (vm_allocate (mach_task_self (), &before, vm_page_size, TRUE),
              "vm_allocate");
  fill (memory, 0);
  ASSERT_RET (vm_inherit (mach_task_self (), memory, vm_page_size,
                          VM_INHERIT_SHARE), "vm_inherit");
  ASSERT_RET (task_create (mach_task_self (), TRUE, &other), "task_create");
  test_thread_start (mach_task_self (), writer, 0);

  start = seconds ();
  for (round = 1; seconds () - start < SECONDS; round++)
    {
      way = round % WAYS;
      /* The page cannot be written now without a page fault.  */
      deallocate (copy_from (other));

      if (round <= TRIALS)
        {
          /* Find out how long the writer takes.  */
          delay = 0;
          wanted = round;
          for (spins = 0; begun != round; spins++)
            spin (1);
          if (least[way] == 0 || spins < least[way])
            least[way] = spins;
        }
      else
        {
          /* Start one of the two up to that time later than the other.  */
          seed = seed * 1103515245 + 12345;
          spins = (seed >> 8) % (2 * least[way] + 2);
          delay = spins <= least[way] ? spins : 0;
          wanted = round;
          if (spins > least[way])
            spin (spins - least[way]);
        }

      copy = copy_from (other);
      for (i = 0; i < words; i++)
        ((unsigned int *) before)[i] = ((volatile unsigned int *) copy)[i];
      copied = round;
      wait_for (&written, round);

      for (i = 0; i < words; i++)
        if (((volatile unsigned int *) copy)[i] != ((unsigned int *) before)[i])
          break;
      copies[way]++;
      wrong[way] += i < words;
      deallocate (copy);
    }

  for (way = 0; way < WAYS; way++)
    {
      printf ("copy-write: %s: %u of %u copies have changed\n", names[way],
              wrong[way], copies[way]);
      sum += wrong[way];
    }
  ASSERT_RET (task_terminate (other), "task_terminate");
  ASSERT (sum == 0, "what was written later is in a copy");
  return 0;
}
