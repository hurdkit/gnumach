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

/* Deallocating a part of an anonymous region gives its pages back, and
   never takes pages away from anybody who can still see them.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/memory_object.h>
#include <mach/message.h>
#include <mach/std_types.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <mach/vm_statistics.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

#define MB (1024UL * 1024UL)
#define RW (VM_PROT_READ | VM_PROT_WRITE)

#ifndef GSYNC_MUTATE
# define GSYNC_TIMED 0x04
# define GSYNC_MUTATE 0x10
#endif

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

static natural_t
free_pages (void)
{
  vm_statistics_data_t stats;

  KERNEL_CALL (vm_statistics (mach_task_self (), &stats));
  return stats.free_count;
}

static unsigned long long
now_usec (void)
{
  time_value_t t;

  KERNEL_CALL (host_get_time (mach_host_self (), &t));
  return (unsigned long long) t.seconds * 1000000ULL + t.microseconds;
}

/* A region with a hole on either side, so that it has an object of its
   own.  */
static vm_address_t
allocate (vm_size_t size)
{
  vm_address_t addr = 0;

  KERNEL_CALL (vm_allocate (mach_task_self (), &addr,
                            size + 2 * vm_page_size, TRUE));
  KERNEL_CALL (vm_deallocate (mach_task_self (), addr,
                              size + 2 * vm_page_size));
  addr += vm_page_size;
  KERNEL_CALL (vm_allocate (mach_task_self (), &addr, size, FALSE));
  return addr;
}

static void
deallocate (vm_address_t addr, vm_size_t size)
{
  KERNEL_CALL (vm_deallocate (mach_task_self (), addr, size));
}

/* The first word of every page depends on the page's place in the
   region, so that a page lost (zero filled again) or taken from another
   place shows.  */
static unsigned int
pattern (unsigned int seed, vm_size_t offset)
{
  return seed + (unsigned int) (offset / vm_page_size) * 2 + 1;
}

static void
fill (vm_address_t base, vm_size_t offset, vm_size_t size, unsigned int seed)
{
  vm_size_t o;

  for (o = offset; o < offset + size; o += vm_page_size)
    *(volatile unsigned int *) (base + o) = pattern (seed, o);
}

/* Compare memory at `addr' with the contents that fill() put at `offset'
   in its region.  */
static void
check (vm_address_t addr, vm_size_t offset, vm_size_t size, unsigned int seed,
       const char *what)
{
  vm_size_t o;

  for (o = 0; o < size; o += vm_page_size)
    if (*(volatile unsigned int *) (addr + o) != pattern (seed, offset + o))
      {
        printf ("%s: page %u holds 0x%x, expected 0x%x\n", what,
                (unsigned int) ((offset + o) / vm_page_size),
                *(volatile unsigned int *) (addr + o),
                pattern (seed, offset + o));
        FAILURE (what);
      }
}

/* The same for memory of another task.  */
static void
check_task (task_t task, vm_address_t addr, vm_size_t offset, vm_size_t size,
            unsigned int seed, const char *what)
{
  vm_offset_t data;
  mach_msg_type_number_t count;

  KERNEL_CALL (vm_read (task, addr, size, &data, &count));
  ASSERT (count == size, "short vm_read");
  check (data, offset, size, seed, what);
  deallocate (data, count);
}

/* `before' pages were free, then `size' bytes were deallocated.  A
   quarter of slack covers what else the kernel does meanwhile.  */
static void
expect_freed (natural_t before, vm_size_t size, const char *what)
{
  natural_t after = free_pages ();
  natural_t pages = size / vm_page_size;

  printf ("%s: free pages %u -> %u, deallocated %u\n",
          what, before, after, pages);
  ASSERT (after >= before + pages - pages / 4, what);
}

/* Cost of partial deallocations, printed for comparison and not
   asserted.  */
static void
test_cost (void)
{
  const vm_size_t size = 64 * MB;
  const vm_size_t block = 16 * vm_page_size;
  unsigned long long start, partial, all;
  unsigned int run, n;
  vm_address_t base;
  vm_size_t o;

  for (run = 0; run < 3; run++)
    {
      base = allocate (size);
      fill (base, 0, size, 1);

      start = now_usec ();
      for (o = block, n = 0; o < size; o += 2 * block, n++)
        deallocate (base + o, block);
      partial = now_usec () - start;
      deallocate (base, size);
      all = now_usec () - start;

      printf ("cost: %u unmaps of %u pages took %llu us, "
              "with the rest of the region %llu us\n",
              n, (unsigned int) (block / vm_page_size), partial, all);
    }
}

static void
test_middle_front_back (void)
{
  const vm_size_t part = 16 * MB;
  vm_address_t base = allocate (3 * part);
  natural_t before;

  fill (base, 0, 3 * part, 2);

  before = free_pages ();
  deallocate (base + part, part);
  expect_freed (before, part, "middle");
  check (base, 0, part, 2, "front after the middle");
  check (base + 2 * part, 2 * part, part, 2, "back after the middle");

  before = free_pages ();
  deallocate (base, part);
  expect_freed (before, part, "front");
  check (base + 2 * part, 2 * part, part, 2, "back after the front");

  before = free_pages ();
  deallocate (base + 2 * part, part);
  expect_freed (before, part, "back");
}

/* What a memory allocator does with a block it reuses.  */
static void
test_replace (void)
{
  const vm_size_t chunk = MB / 2;
  const unsigned int chunks = 64;
  vm_address_t base = allocate (chunks * chunk);
  natural_t before, after;
  unsigned int round, i;

  fill (base, 0, chunks * chunk, 3);
  before = free_pages ();

  for (round = 0; round < 3; round++)
    for (i = 1; i < chunks - 1; i += 2)
      {
        vm_address_t addr = base + i * chunk;

        deallocate (addr, chunk);
        KERNEL_CALL (vm_allocate (mach_task_self (), &addr, chunk, FALSE));
        ASSERT (addr == base + i * chunk, "allocated elsewhere");
        fill (base, i * chunk, chunk, 3 + round);
      }

  after = free_pages ();
  printf ("replace: free pages %u -> %u\n", before, after);
  ASSERT (after + 4 * MB / vm_page_size >= before,
          "replaced blocks keep their old pages");
  for (i = 0; i < chunks; i += 2)
    check (base + i * chunk, i * chunk, chunk, 3, "block never replaced");
  for (i = 1; i < chunks - 1; i += 2)
    check (base + i * chunk, i * chunk, chunk, 5, "replaced block");

  deallocate (base, chunks * chunk);
}

/* The child shares the pages through a copy until either side writes.  */
static void
test_copied_to_child (void)
{
  const vm_size_t part = 4 * MB;
  vm_address_t base = allocate (3 * part);
  task_t child;

  fill (base, 0, 3 * part, 4);
  KERNEL_CALL (task_create (mach_task_self (), TRUE, &child));

  deallocate (base + part, part);
  check_task (child, base, 0, 3 * part, 4, "child of a copied region");
  check (base, 0, part, 4, "parent front");
  check (base + 2 * part, 2 * part, part, 4, "parent back");

  KERNEL_CALL (task_terminate (child));
  deallocate (base, 3 * part);
}

/* The parent wrote after the copy, so its pages are in an object of its
   own, above the one that both see.  */
static void
test_written_after_copy (void)
{
  const vm_size_t part = 8 * MB;
  vm_address_t base = allocate (3 * part);
  natural_t before;
  task_t child;

  fill (base, 0, 3 * part, 5);
  KERNEL_CALL (task_create (mach_task_self (), TRUE, &child));
  fill (base, 0, 3 * part, 6);

  before = free_pages ();
  deallocate (base + part, part);
  expect_freed (before, part, "middle of a written copy");
  check_task (child, base, 0, 3 * part, 5, "child of a written region");
  check (base, 0, part, 6, "parent front");
  check (base + 2 * part, 2 * part, part, 6, "parent back");

  KERNEL_CALL (task_terminate (child));
  deallocate (base, 3 * part);
}

static void
test_shared_with_child (void)
{
  const vm_size_t part = 4 * MB;
  vm_address_t base = allocate (3 * part);
  task_t child;

  fill (base, 0, 3 * part, 7);
  KERNEL_CALL (vm_inherit (mach_task_self (), base, 3 * part,
                           VM_INHERIT_SHARE));
  KERNEL_CALL (task_create (mach_task_self (), TRUE, &child));

  deallocate (base + part, part);
  check_task (child, base, 0, 3 * part, 7, "child sharing the region");

  KERNEL_CALL (vm_deallocate (child, base + 2 * part, part));
  check (base, 0, part, 7, "parent front");
  check (base + 2 * part, 2 * part, part, 7, "parent back");
  check_task (child, base, 0, 2 * part, 7, "child front and middle");

  KERNEL_CALL (task_terminate (child));
  deallocate (base, 3 * part);
}

static void
check_zero (vm_address_t addr, vm_size_t size, const char *what)
{
  vm_size_t o;

  for (o = 0; o < size; o += vm_page_size)
    if (*(volatile unsigned int *) (addr + o) != 0)
      {
        printf ("%s: page %u holds 0x%x\n", what,
                (unsigned int) (o / vm_page_size),
                *(volatile unsigned int *) (addr + o));
        FAILURE (what);
      }
}

static void
allocate_again (vm_address_t addr, vm_size_t size)
{
  vm_address_t where = addr;

  KERNEL_CALL (vm_allocate (mach_task_self (), &where, size, FALSE));
  ASSERT (where == addr, "allocated elsewhere");
}

/* A deallocated part allocated again reads as zero, in the middle of a
   region and at its end.  */
static void
test_hole_reused (void)
{
  const vm_size_t part = 4 * MB;
  vm_address_t base = allocate (3 * part);

  fill (base, 0, 3 * part, 14);
  deallocate (base + part, part);
  allocate_again (base + part, part);
  check_zero (base + part, part, "hole in the middle");
  check (base, 0, part, 14, "before the hole");
  check (base + 2 * part, 2 * part, part, 14, "after the hole");

  deallocate (base + 2 * part, part);
  allocate_again (base + 2 * part, part);
  check_zero (base + 2 * part, part, "hole at the end");
  check (base, 0, part, 14, "before the end");

  deallocate (base, 3 * part);
}

/* The same after a fork and the exit of the child, when the pages of the
   parent are spread over an object and the object below it, and one more
   write merges the two.  With a grandchild, the object below stays.  */
static void
test_hole_after_fork (boolean_t grandchild)
{
  const vm_size_t part = 4 * MB;
  vm_address_t base = allocate (3 * part);
  task_t child, grand = MACH_PORT_NULL;
  vm_size_t o;

  fill (base, 0, 3 * part, 15);
  KERNEL_CALL (task_create (mach_task_self (), TRUE, &child));
  if (grandchild)
    KERNEL_CALL (task_create (child, TRUE, &grand));

  /* Write every fourth page, then lose the child.  */
  for (o = 0; o < 3 * part; o += 4 * vm_page_size)
    fill (base, o, vm_page_size, 16);
  KERNEL_CALL (task_terminate (child));

  deallocate (base + part, part);
  /* A first write to another page merges what can be merged.  */
  fill (base, vm_page_size, vm_page_size, 16);
  allocate_again (base + part, part);
  check_zero (base + part, part, "hole after a fork");

  for (o = 0; o < 3 * part; o += vm_page_size)
    if (o < part || o >= 2 * part)
      check (base + o, o, vm_page_size,
             o % (4 * vm_page_size) == 0 || o == vm_page_size ? 16 : 15,
             "neighbour of the hole after a fork");
  if (grandchild)
    {
      check_task (grand, base, 0, 3 * part, 15, "grandchild");
      KERNEL_CALL (task_terminate (grand));
    }

  deallocate (base, 3 * part);
}

/* One region whose middle is shared with a child, the rest copied.  */
static void
test_mixed_inheritance (void)
{
  const vm_size_t part = 4 * MB;
  vm_address_t base = allocate (3 * part);
  task_t child;
  unsigned int i;

  fill (base, 0, 3 * part, 17);
  KERNEL_CALL (vm_inherit (mach_task_self (), base + part, part,
                           VM_INHERIT_SHARE));
  KERNEL_CALL (task_create (mach_task_self (), TRUE, &child));

  for (i = 0; i < 3; i++)
    deallocate (base + i * part + part / 4, part / 4);
  check_task (child, base, 0, 3 * part, 17, "child of mixed inheritance");
  for (i = 0; i < 3; i++)
    {
      check (base + i * part, i * part, part / 4, 17, "kept start");
      check (base + i * part + part / 2, i * part + part / 2, part / 2, 17,
             "kept end");
    }

  KERNEL_CALL (task_terminate (child));
  for (i = 0; i < 3; i++)
    {
      deallocate (base + i * part, part / 4);
      deallocate (base + i * part + part / 2, part / 2);
    }
}

/* Pages which a deallocation has to keep must not show up when the range
   is allocated again and the old entry grows over it.  */
static void
test_kept_pages_unseen (void)
{
  const vm_size_t part = 4 * MB;
  vm_address_t base = allocate (3 * part);
  vm_offset_t data;
  mach_msg_type_number_t count;

  fill (base, 0, 3 * part, 18);
  /* The copy clears the mark for good, so both ends keep their pages.  */
  KERNEL_CALL (vm_read (mach_task_self (), base, 3 * part, &data, &count));
  deallocate (data, count);
  deallocate (base + 2 * part, part);
  deallocate (base, part);

  allocate_again (base + 2 * part, part);       /* grows the entry upwards */
  allocate_again (base, part);                  /* and downwards */
  check_zero (base + 2 * part, part, "kept pages at the end");
  check_zero (base, part, "kept pages at the start");
  check (base + part, part, part, 18, "middle");
  deallocate (base, 3 * part);
}

/* The same when a collapse puts pages of the object below into the hole.  */
static void
test_collapse_fills_hole (void)
{
  const vm_size_t part = 4 * MB;
  vm_address_t base = allocate (3 * part);
  task_t child;

  fill (base, 0, 3 * part, 19);
  KERNEL_CALL (task_create (mach_task_self (), TRUE, &child));
  fill (base, 0, vm_page_size, 20);     /* a new object with one page */
  deallocate (base + 2 * part, part);
  KERNEL_CALL (task_terminate (child));

  allocate_again (base + 2 * part, part);
  check_zero (base + 2 * part, part, "hole filled by a collapse");
  check (base, 0, vm_page_size, 20, "page written after the fork");
  check (base + vm_page_size, vm_page_size, 2 * part - vm_page_size, 19,
         "pages from before the fork");
  deallocate (base, 3 * part);
}

/* Copies of a region made with vm_read and vm_copy.  */
static void
test_read_and_copy (void)
{
  const vm_size_t part = 4 * MB;
  vm_address_t base = allocate (3 * part);
  vm_address_t other = allocate (3 * part);
  vm_offset_t data;
  mach_msg_type_number_t count;

  fill (base, 0, 3 * part, 8);
  KERNEL_CALL (vm_read (mach_task_self (), base, 3 * part, &data, &count));
  KERNEL_CALL (vm_copy (mach_task_self (), base, 3 * part, other));

  deallocate (base + part, part);
  check (data, 0, 3 * part, 8, "vm_read copy");
  check (other, 0, 3 * part, 8, "vm_copy copy");
  check (base, 0, part, 8, "source front");
  check (base + 2 * part, 2 * part, part, 8, "source back");

  deallocate (data + part, part);
  deallocate (other + part, part);
  check (data + 2 * part, 2 * part, part, 8, "rest of the vm_read copy");
  check (other, 0, part, 8, "rest of the vm_copy copy");

  deallocate (data, count);
  deallocate (other, 3 * part);
  deallocate (base, 3 * part);
}

struct ool_message
{
  mach_msg_header_t header;
  mach_msg_type_long_t type;
  vm_address_t data;
};

/* Send [addr, addr + size) to ourselves out of line and return where it
   arrived.  */
static vm_address_t
through_message (mach_port_t port, vm_address_t addr, vm_size_t size,
                 boolean_t move)
{
  struct ool_message message;
  union
  {
    struct ool_message message;
    char space[256];
  } received;

  memset (&message, 0, sizeof message);
  message.header.msgh_bits
    = MACH_MSGH_BITS (MACH_MSG_TYPE_MAKE_SEND, 0) | MACH_MSGH_BITS_COMPLEX;
  message.header.msgh_size = sizeof message;
  message.header.msgh_remote_port = port;
  message.type.msgtl_header.msgt_longform = TRUE;
  message.type.msgtl_header.msgt_inline = FALSE;
  message.type.msgtl_header.msgt_deallocate = move;
  message.type.msgtl_name = MACH_MSG_TYPE_CHAR;
  message.type.msgtl_size = 8;
  message.type.msgtl_number = size;
  message.data = addr;

  KERNEL_CALL (mach_msg (&message.header, MACH_SEND_MSG, sizeof message, 0,
                         MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE,
                         MACH_PORT_NULL));
  KERNEL_CALL (mach_msg (&received.message.header, MACH_RCV_MSG, 0,
                         sizeof received, port, MACH_MSG_TIMEOUT_NONE,
                         MACH_PORT_NULL));
  return received.message.data;
}

static void
test_out_of_line (void)
{
  const vm_size_t part = 4 * MB;
  vm_address_t base = allocate (3 * part);
  vm_address_t other = allocate (3 * part);
  vm_address_t copied, moved;
  mach_port_t port;

  KERNEL_CALL (mach_port_allocate (mach_task_self (),
                                   MACH_PORT_RIGHT_RECEIVE, &port));
  fill (base, 0, 3 * part, 9);
  copied = through_message (port, base, 3 * part, FALSE);
  deallocate (base + part, part);
  check (copied, 0, 3 * part, 9, "out of line copy");

  /* The kernel moves the object to the message and deletes the
     source.  */
  fill (other, 0, 3 * part, 13);
  moved = through_message (port, other + part, part, TRUE);
  check (moved, part, part, 13, "moved out of line");
  check (other, 0, part, 13, "front after the move");
  check (other + 2 * part, 2 * part, part, 13, "back after the move");

  /* Deallocate a part on each side of the move.  */
  deallocate (moved + part / 4, part / 2);
  deallocate (other + part / 4, part / 2);
  check (moved, part, part / 4, 13, "start of the moved piece");
  check (moved + 3 * part / 4, part + 3 * part / 4, part / 4, 13,
         "end of the moved piece");
  check (other, 0, part / 4, 13, "start of the source");
  check (other + 3 * part / 4, 3 * part / 4, part / 4, 13,
         "rest of the source");

  deallocate (moved, part);
  deallocate (copied, 3 * part);
  deallocate (other, 3 * part);
  deallocate (base, 3 * part);
  KERNEL_CALL (mach_port_mod_refs (mach_task_self (), port,
                                   MACH_PORT_RIGHT_RECEIVE, -1));
}

/* A memory manager that provides zero filled pages, so that one memory
   object can be mapped twice.  */

#define PAGER_INIT              2200
#define PAGER_DATA_REQUEST      2203

static mach_port_t pager_port;

/* Return the data of the next item of a message and step past it.  */
static void *
next_item (char **cursor)
{
  mach_msg_type_t *type = (mach_msg_type_t *) *cursor;
  char *data = *cursor + sizeof *type;
  vm_size_t bytes = (type->msgt_size * type->msgt_number + 7) / 8;

  *cursor = data + ((bytes + sizeof (uintptr_t) - 1)
                    & ~(sizeof (uintptr_t) - 1));
  return data;
}

static void
pager (void *arg)
{
  union
  {
    mach_msg_header_t header;
    char space[256];
  } message;

  for (;;)
    {
      char *cursor = message.space + sizeof message.header;
      mach_port_t control;

      KERNEL_CALL (mach_msg (&message.header, MACH_RCV_MSG, 0, sizeof message,
                             pager_port, MACH_MSG_TIMEOUT_NONE,
                             MACH_PORT_NULL));
      if (message.header.msgh_id == PAGER_INIT)
        {
          control = *(mach_port_t *) next_item (&cursor);
          KERNEL_CALL (memory_object_ready (control, FALSE,
                                            MEMORY_OBJECT_COPY_DELAY));
        }
      else if (message.header.msgh_id == PAGER_DATA_REQUEST)
        {
          vm_offset_t offset;
          vm_size_t length;
          vm_address_t data = 0;

          control = *(mach_port_t *) next_item (&cursor);
          offset = *(vm_offset_t *) next_item (&cursor);
          length = *(vm_size_t *) next_item (&cursor);
          KERNEL_CALL (vm_allocate (mach_task_self (), &data, length, TRUE));
          KERNEL_CALL (memory_object_data_supply (control, offset, data,
                                                  length, TRUE, VM_PROT_NONE,
                                                  FALSE, MACH_PORT_NULL));
        }
    }
}

static void
test_object_mapped_twice (void)
{
  const vm_size_t part = 256 * 1024;
  vm_address_t first = 0, second = 0;

  KERNEL_CALL (mach_port_allocate (mach_task_self (),
                                   MACH_PORT_RIGHT_RECEIVE, &pager_port));
  KERNEL_CALL (mach_port_insert_right (mach_task_self (), pager_port,
                                       pager_port, MACH_MSG_TYPE_MAKE_SEND));
  test_thread_start (mach_task_self (), pager, NULL);

  KERNEL_CALL (vm_map (mach_task_self (), &first, 3 * part, 0, TRUE,
                       pager_port, 0, FALSE, RW, RW, VM_INHERIT_NONE));
  KERNEL_CALL (vm_map (mach_task_self (), &second, 3 * part, 0, TRUE,
                       pager_port, 0, FALSE, RW, RW, VM_INHERIT_NONE));

  /* The pages are dirty, and the memory manager never sees them: were
     they dropped, it would supply zeros.  */
  fill (first, 0, 3 * part, 10);
  check (second, 0, 3 * part, 10, "second mapping");

  deallocate (first + part, part);
  check (second, 0, 3 * part, 10, "second mapping after the middle");
  deallocate (second, part);
  check (first, 0, part, 10, "first mapping after the second");
  check (second + part, part, 2 * part, 10, "rest of the second mapping");
}

static void
test_wired (void)
{
  const vm_size_t part = 8 * MB;
  vm_address_t base = allocate (3 * part);
  natural_t before;

  KERNEL_CALL (vm_wire (host_priv (), mach_task_self (), base, 3 * part, RW));
  fill (base, 0, 3 * part, 11);

  before = free_pages ();
  deallocate (base + part, part);
  expect_freed (before, part, "middle of a wired region");
  check (base, 0, part, 11, "wired front");
  check (base + 2 * part, 2 * part, part, 11, "wired back");

  deallocate (base, 3 * part);
}

/* Waking and waiting on a word of another task maps its page into the
   kernel for a moment.  */
static void
test_remote_gsync (void)
{
  const vm_size_t size = 4 * vm_page_size;
  vm_address_t addr = 0;
  vm_offset_t data;
  mach_msg_type_number_t count;
  task_t child;
  kern_return_t kr;
  vm_size_t o;

  KERNEL_CALL (task_create (mach_task_self (), FALSE, &child));
  KERNEL_CALL (vm_allocate (child, &addr, size, TRUE));

  for (o = 0; o < size; o += vm_page_size)
    {
      /* Nobody waits, so the only effect is the store.  gsync_wake has
         no reply: what comes back is the result of sending it.  */
      kr = gsync_wake (child, addr + o, 0x5a5a, GSYNC_MUTATE);
      ASSERT_RET (kr, "gsync_wake");
    }
  for (o = 0; o < size; o += vm_page_size)
    {
      /* The word holds another value, so this returns at once.  */
      kr = gsync_wait (child, addr + o, 0, 0, 100, GSYNC_TIMED);
      ASSERT (kr == KERN_INVALID_ARGUMENT, "wait on another value");
    }

  KERNEL_CALL (vm_read (child, addr, size, &data, &count));
  for (o = 0; o < size; o += vm_page_size)
    ASSERT (*(unsigned int *) (data + o) == 0x5a5a,
            "value stored in another task");

  deallocate (data, count);
  KERNEL_CALL (task_terminate (child));
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  test_cost ();
  test_copied_to_child ();
  test_shared_with_child ();
  test_hole_reused ();
  test_hole_after_fork (FALSE);
  test_hole_after_fork (TRUE);
  test_mixed_inheritance ();
  test_kept_pages_unseen ();
  test_collapse_fills_hole ();
  test_read_and_copy ();
  test_out_of_line ();
  test_object_mapped_twice ();
  test_remote_gsync ();
  /* The tests below fail when partial deallocation keeps pages.  */
  test_middle_front_back ();
  test_replace ();
  test_written_after_copy ();
  test_wired ();
  return 0;
}
