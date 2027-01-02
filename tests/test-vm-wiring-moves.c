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

/* Memory which is wired can get another page at the same address: when a page
   that was shared until then is copied, or when the memory is replaced.  The
   wiring of the old page has to be given back then, and unwiring the memory
   must not look for it at the new one.

   Each case wires some pages, lets that happen, looks at the contents, and
   unwires them.  Afterwards no more pages of the machine may be wired than
   before.  The kernel stopped at the cases which copy a page.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/mach_types.h>
#include <mach/memory_object.h>
#include <mach/message.h>
#include <mach/vm_statistics.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

/* Pages of each region.  Page tables count as wired too, so fewer than half
   as many are no error.  */
#define PAGES		32

#define RACE_SECONDS	5

#define OBJECT_INIT		2200
#define OBJECT_DATA_REQUEST	2203

#define SIZE		(PAGES * vm_page_size)
#define RW		(VM_PROT_READ | VM_PROT_WRITE)

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

static int bad;

static unsigned int
wired_pages (void)
{
  vm_statistics_data_t stats;

  KERNEL_CALL (vm_statistics (mach_task_self (), &stats));
  return stats.wire_count;
}

static void
fill (vm_address_t region, int value)
{
  unsigned int i;

  for (i = 0; i < PAGES; i++)
    *(volatile int *) (region + i * vm_page_size) = value + i;
}

static void
check (vm_address_t region, int value, const char *what)
{
  unsigned int i;

  for (i = 0; i < PAGES; i++)
    if (*(volatile int *) (region + i * vm_page_size) != value + (int) i)
      {
        printf ("%s: page %u is wrong\n", what, i);
        bad++;
        return;
      }
}

/* Return new memory which is filled with VALUE.  */
static vm_address_t
new_region (int value)
{
  vm_address_t region;

  KERNEL_CALL (vm_allocate (mach_task_self (), &region, SIZE, TRUE));
  fill (region, value);
  return region;
}

/* Return a copy of REGION.  The pages are shared until one is written.  */
static vm_address_t
copy_of (vm_address_t region)
{
  mach_msg_type_number_t count;
  vm_offset_t copy;

  KERNEL_CALL (vm_read (mach_task_self (), region, SIZE, &copy, &count));
  return copy;
}

static void
protect (vm_address_t region, vm_prot_t prot)
{
  KERNEL_CALL (vm_protect (mach_task_self (), region, SIZE, FALSE, prot));
}

/* Wire REGION for the access PROT, or unwire it if that is VM_PROT_NONE.  */
static void
wire (vm_address_t region, vm_prot_t prot)
{
  KERNEL_CALL (vm_wire (host_priv (), mach_task_self (), region, SIZE, prot));
}

static void
release (vm_address_t region)
{
  KERNEL_CALL (vm_deallocate (mach_task_self (), region, SIZE));
}

static task_t
new_child (void)
{
  task_t child;

  KERNEL_CALL (task_create (mach_task_self (), TRUE, &child));
  return child;
}

static void
end_child (task_t child)
{
  KERNEL_CALL (task_terminate (child));
  KERNEL_CALL (mach_port_deallocate (mach_task_self (), child));
}

/* The memory is replaced by vm_write.  The child still has the old pages.  */
static void
replaced (void)
{
  vm_address_t region = new_region (100), data = new_region (200);
  task_t child = new_child ();

  protect (region, VM_PROT_READ);
  wire (region, VM_PROT_READ);
  protect (region, RW);
  KERNEL_CALL (vm_write (mach_task_self (), region, data, SIZE));
  check (region, 200, "replaced");
  wire (region, VM_PROT_NONE);
  end_child (child);
  release (data);
  release (region);
}

/* The memory cannot be accessed for a while.  */
static void
no_access (void)
{
  vm_address_t region = new_region (100);

  wire (region, RW);
  protect (region, VM_PROT_NONE);
  protect (region, RW);
  check (region, 100, "no access");
  wire (region, RW);
  protect (region, VM_PROT_NONE);
  release (region);
}

/* A child gets a copy of wired memory, which is written then.  */
static void
child_copies (void)
{
  vm_address_t region = new_region (100);
  task_t child;

  wire (region, RW);
  child = new_child ();
  fill (region, 200);
  check (region, 200, "child");
  end_child (child);
  wire (region, VM_PROT_NONE);
  release (region);
}

/* A shared page is wired while it can only be read, and copied when it is
   written later.  Without UNWIRE the memory is released as it is.  */
static void
copied (boolean_t unwire)
{
  vm_address_t region = new_region (100), copy = copy_of (region);

  protect (copy, VM_PROT_READ);
  wire (copy, VM_PROT_READ);
  protect (copy, RW);
  fill (copy, 200);
  check (copy, 200, "copied");
  check (region, 100, "copied from");
  if (unwire)
    wire (copy, VM_PROT_NONE);
  release (copy);
  release (region);
}

/* The original of a wired copy is written: the kernel puts the old contents
   into another page for the copy.  It does so for memory which is shared, here
   with a child.  */
static void
pushed (boolean_t unwire)
{
  vm_address_t region = new_region (100), copy;
  task_t child;

  KERNEL_CALL (vm_inherit (mach_task_self (), region, SIZE,
                           VM_INHERIT_SHARE));
  child = new_child ();
  copy = copy_of (region);
  protect (copy, VM_PROT_READ);
  wire (copy, VM_PROT_READ);
  fill (region, 200);
  check (copy, 100, "pushed");
  check (region, 200, "pushed from");
  if (unwire)
    wire (copy, VM_PROT_NONE);
  release (copy);
  release (region);
  end_child (child);
}

static void
unwired_first (void)
{
  copied (TRUE);
  pushed (TRUE);
}

static void
released_wired (void)
{
  copied (FALSE);
  pushed (FALSE);
}

/* A child does the same, and is terminated with its wired memory.  */

static volatile int *child_is_done;

static void
child_wires (void *arg)
{
  vm_address_t region = new_region (100), copy = copy_of (region);

  protect (copy, VM_PROT_READ);
  wire (copy, VM_PROT_READ);
  protect (copy, RW);
  fill (copy, 200);
  *child_is_done = 1;
  for (;;)
    msleep (1000);
}

static void
child_ends (void)
{
  vm_address_t shared = new_region (0);
  task_t child;
  int i;

  KERNEL_CALL (vm_inherit (mach_task_self (), shared, SIZE,
                           VM_INHERIT_SHARE));
  child_is_done = (volatile int *) shared;
  child = new_child ();
  KERNEL_CALL (mach_port_insert_right (child, host_priv (), host_priv (),
                                       MACH_MSG_TYPE_COPY_SEND));
  test_thread_start (child, child_wires, 0);
  for (i = 0; i < 1000 && !*child_is_done; i++)
    msleep (10);
  ASSERT (*child_is_done, "the child did not wire its memory");
  end_child (child);
  release (shared);
}

/* Wired pages are given to a memory object.  The kernel takes them out of the
   memory.  */

static mach_port_t object;
static volatile int object_is_right;

static void
read_object (void *arg)
{
  vm_address_t region = 0;

  KERNEL_CALL (vm_map (mach_task_self (), &region, SIZE, 0, TRUE, object, 0,
                       FALSE, VM_PROT_READ, VM_PROT_READ, VM_INHERIT_NONE));
  check (region, 300, "memory object");
  release (region);
  object_is_right = 1;
  thread_terminate (mach_thread_self ());
  FAILURE ("thread_terminate");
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

static void
given_away (void)
{
  union
  {
    mach_msg_header_t header;
    char space[256];
  } message;
  mach_port_t control;
  vm_address_t region;
  boolean_t supplied = FALSE;
  char *cursor;

  KERNEL_CALL (mach_port_allocate (mach_task_self (), MACH_PORT_RIGHT_RECEIVE,
                                   &object));
  KERNEL_CALL (mach_port_insert_right (mach_task_self (), object, object,
                                       MACH_MSG_TYPE_MAKE_SEND));
  object_is_right = 0;
  test_thread_start (mach_task_self (), read_object, 0);
  while (!supplied)
    {
      KERNEL_CALL (mach_msg (&message.header, MACH_RCV_MSG, 0, sizeof message,
                             object, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
      cursor = message.space + sizeof message.header;
      control = *(mach_port_t *) next_item (&cursor);
      switch (message.header.msgh_id)
        {
        case OBJECT_INIT:
          KERNEL_CALL (memory_object_ready (control, FALSE,
                                            MEMORY_OBJECT_COPY_DELAY));
          break;

        case OBJECT_DATA_REQUEST:
          region = new_region (300);
          wire (region, RW);
          KERNEL_CALL (memory_object_data_supply (control, 0, region, SIZE,
                                                  TRUE, VM_PROT_NONE, FALSE,
                                                  MACH_PORT_NULL));
          supplied = TRUE;
          break;
        }
    }
  while (!object_is_right)
    msleep (10);
  KERNEL_CALL (mach_port_destroy (mach_task_self (), object));
}

/* One thread writes to shared memory all the time, another one takes copies of
   it, wires, writes and unwires them.  So the pages of a copy can be replaced
   at any time.  */

static volatile boolean_t racing;
static volatile unsigned int writes;
static vm_address_t raced;

static void
write_raced (void *arg)
{
  int value;

  for (value = 1; racing; value++)
    {
      fill (raced, value);
      writes++;
    }
  writes = 0;
  thread_terminate (mach_thread_self ());
  FAILURE ("thread_terminate");
}

static void
race (void)
{
  time_value_t start, now;
  unsigned int rounds = 0;
  vm_address_t copy;
  task_t child;

  raced = new_region (0);
  KERNEL_CALL (vm_inherit (mach_task_self (), raced, SIZE, VM_INHERIT_SHARE));
  child = new_child ();
  racing = TRUE;
  test_thread_start (mach_task_self (), write_raced, 0);
  while (writes == 0)
    msleep (1);

  KERNEL_CALL (host_get_time (mach_host_self (), &start));
  do
    {
      copy = copy_of (raced);
      protect (copy, VM_PROT_READ);
      wire (copy, VM_PROT_READ);
      if (rounds % 2)
        {
          protect (copy, RW);
          fill (copy, 100);
          check (copy, 100, "race");
        }
      if (rounds % 3)
        wire (copy, VM_PROT_NONE);
      release (copy);
      rounds++;
      KERNEL_CALL (host_get_time (mach_host_self (), &now));
    }
  while (now.seconds - start.seconds < RACE_SECONDS);

  printf ("race: %u copies while all pages were written %u times\n", rounds,
          writes);
  racing = FALSE;
  while (writes != 0)
    msleep (1);
  release (raced);
  end_child (child);
}

static void
run (const char *name, void (*part) (void))
{
  unsigned int before, after, i;

  before = wired_pages ();
  part ();

  /* A task which was terminated may need a moment.  */
  for (i = 0; i < 100; i++)
    {
      after = wired_pages ();
      if (after < before + PAGES / 2)
        break;
      msleep (10);
    }

  if (after >= before + PAGES / 2)
    {
      printf ("%s: %u more pages are wired than before\n", name,
              after - before);
      bad++;
    }
  else
    printf ("%s: done\n", name);
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  run ("replaced", replaced);
  run ("no access", no_access);
  run ("child", child_copies);
  run ("given away", given_away);
  run ("copied and unwired", unwired_first);
  run ("copied and released", released_wired);
  run ("child ends", child_ends);
  run ("race", race);
  ASSERT (bad == 0, "wired memory went wrong");
  return 0;
}
