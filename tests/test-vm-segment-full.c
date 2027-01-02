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

/* Use more wired memory than one part of the physical memory has.

   The kernel divides the physical memory into segments, because there are
   devices which can only reach the first 16 MiB, or the first 4 GiB.  It takes
   pages from the last segment first.  When few are left there, threads which
   want one wait for the pageout daemon.  But when all pages of the segment are
   wired, the daemon cannot get any back.  Then the pages of another segment
   have to do.

   Here a thread wires memory, some pages at a time.  In the end more is in use
   than the last segment has.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/mach_types.h>
#include <mach/host_info.h>
#include <mach/message.h>
#include <mach/vm_statistics.h>
#include <mach/vm_wire.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_host.user.h>

/* How many pages are wired at a time.  */
#define STEP 64

/* The kernel keeps a twentieth of each segment for itself.  Of the rest, so
   many pages stay free.  That is a quarter of what the first segment has, and
   less than what is free there.  So the last segment has nothing left before
   that.  */
#define KEPT 20
#define LEFT 1000

/* It stands still if nothing happens for so many tenths of a second.  */
#define LIMIT 200

static vm_size_t enough;
static volatile unsigned int steps;
static volatile bool finished;

static vm_size_t
free_pages (void)
{
  vm_statistics_data_t stats;
  int err;

  err = vm_statistics (mach_task_self (), &stats);
  ASSERT_RET (err, "vm_statistics");
  return stats.free_count;
}

/* Wait for a tenth of a second.  Not with msleep, which makes a new port each
   time: soon the kernel would want a page for them.  */
static void
wait_a_little (mach_port_t port)
{
  mach_msg (NULL, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, 0, port, 100,
            MACH_PORT_NULL);
}

static void
use_memory (void *arg)
{
  vm_address_t address;
  int err;

  while (free_pages () > enough)
    {
      err = vm_allocate (mach_task_self (), &address, STEP * vm_page_size,
                         TRUE);
      ASSERT_RET (err, "vm_allocate");
      err = vm_wire (host_priv (), mach_task_self (), address,
                     STEP * vm_page_size, VM_PROT_READ | VM_PROT_WRITE);
      ASSERT_RET (err, "vm_wire");
      steps++;
    }

  finished = true;
  thread_terminate (mach_thread_self ());
}

/* Memory which is not wired has to be there as well.  */
static void
use_a_little_more (void)
{
  vm_address_t address;
  volatile unsigned int *word;
  unsigned int i;
  int err;

  err = vm_allocate (mach_task_self (), &address, STEP * vm_page_size, TRUE);
  ASSERT_RET (err, "vm_allocate");
  for (i = 0; i < STEP; i++)
    {
      word = (volatile unsigned int *) (address + i * vm_page_size);
      ASSERT (*word == 0, "a new page is not empty");
      *word = i + 1;
    }
  for (i = 0; i < STEP; i++)
    {
      word = (volatile unsigned int *) (address + i * vm_page_size);
      ASSERT (*word == i + 1, "a page has lost what was in it");
    }
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  host_basic_info_data_t info;
  mach_msg_type_number_t count = HOST_BASIC_INFO_COUNT;
  mach_port_t port = mach_reply_port ();
  unsigned int last = 0, idle = 0;
  int err;

  err = host_info (mach_host_self (), HOST_BASIC_INFO, (host_info_t) &info,
                   &count);
  ASSERT_RET (err, "host_info");
  enough = info.memory_size / vm_page_size / KEPT + LEFT;
  printf ("%lu pages are free, wire all but %lu\n",
          (unsigned long) free_pages (), (unsigned long) enough);

  test_thread_start (mach_task_self (), use_memory, NULL);
  while (!finished)
    {
      wait_a_little (port);
      if (steps != last)
        {
          last = steps;
          idle = 0;
        }
      else if (++idle == LIMIT)
        {
          printf ("%u pages are wired, %lu are free\n", last * STEP,
                  (unsigned long) free_pages ());
          FAILURE ("nobody gets the free pages");
        }
    }

  use_a_little_more ();
  printf ("%u pages are wired, %lu are free\n", steps * STEP,
          (unsigned long) free_pages ());
  return 0;
}
