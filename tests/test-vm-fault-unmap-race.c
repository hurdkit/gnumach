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

/* Deallocating a region while another processor is in the middle of using
   its pages.

   A copy on write fault copies the page into a new shadow object and then
   collapses the object below into it, and at the end of the collapse the
   object is unlocked for a moment.  The deallocation waits for exactly that
   lock and must not free the page of the fault.  When it goes wrong the
   kernel panics, on an assertion in vm_fault or on a page without an object.

   A vm_read of wired memory copies it with the map unlocked.  The second
   part deallocates in the middle of such reads, which must not crash the
   kernel; the kernel keeps the pages of a copy it is making.

   Needs two processors, and either a second processor set or the user
   threads of the default one on all processors.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/mach_types.h>
#include <mach/message.h>
#include <mach/processor_info.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

/* The collapse moves this many pages, so this sets how long the
   deallocation can arrive too early for the lock and still get it.  */
#define PAGES		2048
#define WIRED_PAGES	256
#define CALIBRATIONS	4
#define STEPS		64
#define ROUNDS		(3 * STEPS)

#define RW (VM_PROT_READ | VM_PROT_WRITE)

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

static mach_port_t port;
static mach_msg_header_t *volatile target;
static volatile mach_msg_return_t received;
static volatile vm_address_t wired;
static vm_offset_t read_data;
static mach_msg_type_number_t read_count;
static volatile kern_return_t read_result;
static void (*volatile job) (void);
static unsigned int go, done, round;

/* The kernel writes the message to the region, so the fault is the same as
   for a store, but a region that is gone gives an error instead of an
   exception.  */
static void
receive_into_region (void)
{
  received = mach_msg (target, MACH_RCV_MSG, 0, 256, port,
                       MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
}

static void
read_wired_region (void)
{
  read_result = vm_read (mach_task_self (), wired,
                         WIRED_PAGES * vm_page_size, &read_data, &read_count);
}

/* Do the job of each round when it is told to.  */
static void
worker (void *arg)
{
  unsigned int next;

  for (next = 1;; next++)
    {
      while (__atomic_load_n (&go, __ATOMIC_ACQUIRE) != next)
        ;
      job ();
      __atomic_store_n (&done, next, __ATOMIC_RELEASE);
    }
}

/* Where there is a second processor set, move THREAD to it, so that it
   runs on another processor than the main thread.  */
static void
use_other_processors (thread_t thread)
{
  processor_set_name_array_t psets = 0;
  mach_msg_type_number_t npsets = 0, i;
  mach_port_t assigned = MACH_PORT_NULL;

  KERNEL_CALL (task_get_assignment (mach_task_self (), &assigned));
  KERNEL_CALL (host_processor_sets (mach_host_self (), &psets, &npsets));
  for (i = 0; i < npsets; i++)
    {
      mach_port_t control = MACH_PORT_NULL;

      if (psets[i] == assigned)
        continue;
      KERNEL_CALL (host_processor_set_priv (host_priv (), psets[i],
                                            &control));
      KERNEL_CALL (thread_assign (thread, control));
      return;
    }
}

/* A region of one map entry that is still marked for copying, although the
   copy is gone: the first store makes a shadow object and collapses it.  */
static vm_address_t
copied_region (vm_size_t size)
{
  vm_address_t addr = 0;
  vm_offset_t data, o;
  mach_msg_type_number_t count;

  KERNEL_CALL (vm_allocate (mach_task_self (), &addr,
                            size + 2 * vm_page_size, TRUE));
  KERNEL_CALL (vm_deallocate (mach_task_self (), addr,
                              size + 2 * vm_page_size));
  addr += vm_page_size;
  KERNEL_CALL (vm_allocate (mach_task_self (), &addr, size, FALSE));
  for (o = 0; o < size; o += vm_page_size)
    *(volatile unsigned int *) (addr + o) = 1;

  KERNEL_CALL (vm_read (mach_task_self (), addr, size, &data, &count));
  KERNEL_CALL (vm_deallocate (mach_task_self (), data, count));

  /* Without translations to remove, the deallocation gets to the lock of
     the object at once.  */
  KERNEL_CALL (vm_protect (mach_task_self (), addr, size, FALSE,
                           VM_PROT_NONE));
  KERNEL_CALL (vm_protect (mach_task_self (), addr, size, FALSE, RW));
  return addr;
}

static void
send_message (void)
{
  mach_msg_header_t message;

  memset (&message, 0, sizeof message);
  message.msgh_bits = MACH_MSGH_BITS (MACH_MSG_TYPE_MAKE_SEND, 0);
  message.msgh_size = sizeof message;
  message.msgh_remote_port = port;
  KERNEL_CALL (mach_msg (&message, MACH_SEND_MSG, sizeof message, 0,
                         MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE,
                         MACH_PORT_NULL));
}

/* Wait for the worker to finish the round, but no longer than LIMIT
   turns.  */
static unsigned long
wait_done (unsigned long limit)
{
  unsigned long turns;

  for (turns = 0; turns < limit; turns++)
    if (__atomic_load_n (&done, __ATOMIC_ACQUIRE) == round)
      break;
  return turns;
}

/* Start the job of a new round and return how long to wait before the
   deallocation: all of it while calibrating, then a growing part.  A job
   can take longer than it did while calibrating, so the rounds added
   while one of the two orders has not come up yet stretch the waits.  */
static unsigned long
start_round (unsigned int number, unsigned long whole)
{
  unsigned long part;

  round++;
  __atomic_store_n (&go, round, __ATOMIC_RELEASE);
  if (number <= CALIBRATIONS)
    return ~0UL;
  part = whole / STEPS * (number % STEPS);
  if (number > CALIBRATIONS + ROUNDS)
    part <<= 1 + (number - CALIBRATIONS - ROUNDS - 1) / STEPS;
  return part;
}

/* Whether round NUMBER is to be run, FIRST and SECOND being how often each
   order has come up so far.  */
static boolean_t
more_rounds (unsigned int number, unsigned int first, unsigned int second)
{
  if (number <= CALIBRATIONS + ROUNDS)
    return TRUE;
  return number <= CALIBRATIONS + 2 * ROUNDS && (first == 0 || second == 0);
}

static void
race_fault (void)
{
  const vm_size_t size = PAGES * vm_page_size;
  unsigned long whole = 0, limit;
  unsigned int number, written = 0, gone = 0;

  job = receive_into_region;
  for (number = 1; more_rounds (number, written, gone); number++)
    {
      vm_address_t base = copied_region (size);

      target = (mach_msg_header_t *) (base + size - vm_page_size);
      send_message ();

      limit = wait_done (start_round (number, whole));
      KERNEL_CALL (vm_deallocate (mach_task_self (), base, size));
      wait_done (~0UL);

      if (number <= CALIBRATIONS)
        {
          ASSERT (received == MACH_MSG_SUCCESS, "undisturbed receive");
          if (limit > whole)
            whole = limit;
        }
      else if (received == MACH_MSG_SUCCESS)
        written++;
      else
        {
          ASSERT (received == MACH_RCV_INVALID_DATA, "receive");
          gone++;
        }
    }

  printf ("fault takes %lu turns; written before the deallocation %u, "
          "region gone %u\n", whole, written, gone);
  /* Both orders came up, so the moments in between were tried too.  */
  ASSERT (written > 0 && gone > 0, "the race was never tried");
}

static void
race_wired_read (void)
{
  const vm_size_t size = WIRED_PAGES * vm_page_size;
  unsigned long whole = 0, limit;
  unsigned int number, copied = 0, refused = 0;

  job = read_wired_region;
  for (number = 1; more_rounds (number, copied, refused); number++)
    {
      vm_address_t base = 0;
      vm_offset_t o;

      KERNEL_CALL (vm_allocate (mach_task_self (), &base, size, TRUE));
      KERNEL_CALL (vm_wire (host_priv (), mach_task_self (), base, size, RW));
      for (o = 0; o < size; o += vm_page_size)
        *(volatile unsigned int *) (base + o) = o / vm_page_size + 1;
      wired = base;

      limit = wait_done (start_round (number, whole));
      /* The calibration rounds leave the region alone until the end.  */
      if (number > CALIBRATIONS)
        KERNEL_CALL (vm_deallocate (mach_task_self (), base + size / 4,
                                    size / 2));
      wait_done (~0UL);

      if (number <= CALIBRATIONS && limit > whole)
        whole = limit;
      if (read_result == KERN_SUCCESS)
        {
          for (o = 0; o < size; o += vm_page_size)
            ASSERT (*(unsigned int *) (read_data + o)
                    == o / vm_page_size + 1, "page read from wired memory");
          KERNEL_CALL (vm_deallocate (mach_task_self (), read_data,
                                      read_count));
          if (number > CALIBRATIONS)
            copied++;
        }
      else
        {
          ASSERT (read_result == KERN_INVALID_ADDRESS, "vm_read");
          ASSERT (number > CALIBRATIONS, "undisturbed vm_read");
          refused++;
        }
      KERNEL_CALL (vm_deallocate (mach_task_self (), base, size));
    }

  printf ("wired read takes %lu turns; read before the deallocation %u, "
          "refused %u\n", whole, copied, refused);
  ASSERT (copied > 0 && refused > 0, "the race was never tried");
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  host_basic_info_data_t info;
  mach_msg_type_number_t count = HOST_BASIC_INFO_COUNT;

  KERNEL_CALL (host_info (mach_host_self (), HOST_BASIC_INFO,
                          (host_info_t) &info, &count));
  if (info.avail_cpus < 2)
    {
      printf ("SKIPPED: one processor only, nothing to race with\n");
      return 0;
    }

  KERNEL_CALL (mach_port_allocate (mach_task_self (),
                                   MACH_PORT_RIGHT_RECEIVE, &port));
  use_other_processors (test_thread_start (mach_task_self (), worker, 0));

  race_fault ();
  race_wired_read ();
  return 0;
}
