/*
 *  Copyright (C) 2027 Free Software Foundation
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
 * Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
 */

/*
 * Pieces of messages, and a read, whose length does not fit into 32 bits:
 * 512 MB are 4 G bits, and a read of 4 GB has no place in its count.
 *
 * The memory is only mapped.  Nothing but its first and last word is
 * touched.
 */

#include <mach/message.h>
#include <mach/mach_types.h>

#include <syscalls.h>
#include <testlib.h>

#include <mach.user.h>
#include <mach_port.user.h>

#define BIG	((vm_size_t) 1 << 29)	/* 512 MB */
#define FOUR	((vm_size_t) 1 << 32)	/* 4 GB */

#define FIRST	0x11223344
#define LAST	0x55667788

static int wrong;

#define WRONG(...) do {					\
    printf ("WRONG: ");					\
    printf (__VA_ARGS__);				\
    printf ("\n");					\
    wrong++;						\
  } while (0)

/* A message with one out-of-line piece: NUMBER items of SIZE bits at DATA.  */
struct piece
{
  mach_msg_header_t head;
  mach_msg_type_long_t type;
  vm_address_t data;
};

static mach_msg_return_t
send_piece (mach_port_t name, mach_msg_type_name_t right,
	    vm_address_t data, mach_msg_type_size_t size,
	    mach_msg_type_number_t number)
{
  struct piece m;

  memset (&m, 0, sizeof m);
  m.head.msgh_bits = MACH_MSGH_BITS (right, 0) | MACH_MSGH_BITS_COMPLEX;
  m.head.msgh_size = (char *) (&m.data + 1) - (char *) &m;
  m.head.msgh_remote_port = name;
  m.head.msgh_id = 4711;
  m.type.msgtl_header.msgt_longform = TRUE;
  m.type.msgtl_header.msgt_inline = FALSE;
  m.type.msgtl_name = MACH_MSG_TYPE_BYTE;
  m.type.msgtl_size = size;
  m.type.msgtl_number = number;
  m.data = data;

  return mach_msg (&m.head, MACH_SEND_MSG, m.head.msgh_size, 0,
		   MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
}

/* 512 MB of memory.  */
static vm_address_t
big_region (void)
{
  vm_address_t at = 0;
  kern_return_t kr;

  kr = vm_allocate (mach_task_self (), &at, BIG, TRUE);
  ASSERT_RET (kr, "vm_allocate 512 MB");
  *(volatile int *) at = FIRST;
  *(volatile int *) (at + BIG - sizeof (int)) = LAST;
  return at;
}

static mach_port_t
receive_right (void)
{
  mach_port_t port;
  kern_return_t kr;

  kr = mach_port_allocate (mach_task_self (), MACH_PORT_RIGHT_RECEIVE, &port);
  ASSERT_RET (kr, "mach_port_allocate");
  return port;
}

/* 4 GB of memory read: the count of the reply has 32 bits.  */
static void
test_read (void)
{
#if defined(__x86_64__)
  vm_address_t at = 0;
  pointer_t data = 0;
  mach_msg_type_number_t count;
  kern_return_t kr;

  kr = vm_allocate (mach_task_self (), &at, FOUR, TRUE);
  ASSERT_RET (kr, "vm_allocate 4 GB");

  count = 0x5a5a;
  kr = vm_read (mach_task_self (), at, FOUR, &data, &count);
  if (kr != KERN_INVALID_ARGUMENT)
    WRONG ("vm_read of 4 GB: %s (0x%x)", e2s (kr), kr);
  else
    printf ("4 GB refused\n");

  count = 0x5a5a;
  data = 0;
  kr = vm_read (mach_task_self (), at, FOUR - vm_page_size, &data, &count);
  if (kr != KERN_SUCCESS)
    WRONG ("vm_read of 4 GB less a page: %s (0x%x)", e2s (kr), kr);
  else if (count != FOUR - vm_page_size)
    WRONG ("vm_read of 4 GB less a page: count 0x%x", (unsigned) count);
  else
    printf ("4 GB less a page: count 0x%x\n", (unsigned) count);

  if (data != 0)
    kr = vm_deallocate (mach_task_self (), (vm_address_t) data,
			FOUR - vm_page_size);
  kr = vm_deallocate (mach_task_self (), at, FOUR);
#else /* !__x86_64__ */
  printf ("4 GB does not fit in this address space, read left out\n");
#endif
}

/* A piece sent to a port of ours, then the port destroyed with it.  */
static void
test_destroy (void)
{
  vm_address_t at = big_region ();
  mach_port_t port;
  mach_msg_return_t mr;
  kern_return_t kr;

  port = receive_right ();
  mr = send_piece (port, MACH_MSG_TYPE_MAKE_SEND, at, 8, BIG);
  if (mr != MACH_MSG_SUCCESS)
    WRONG ("send of 512 MB of bytes: %s", e2s (mr));
  kr = mach_port_destroy (mach_task_self (), port);
  ASSERT_RET (kr, "mach_port_destroy");
  printf ("512 MB of bytes, the port destroyed\n");

  port = receive_right ();
  mr = send_piece (port, MACH_MSG_TYPE_MAKE_SEND, at, 4096, 1u << 20);
  if (mr != MACH_MSG_SUCCESS)
    WRONG ("send of 1 M items of 4096 bits: %s", e2s (mr));
  kr = mach_port_destroy (mach_task_self (), port);
  ASSERT_RET (kr, "mach_port_destroy");
  printf ("512 MB in 4096-bit items, the port destroyed\n");

  vm_deallocate (mach_task_self (), at, BIG);
}

/* A piece sent to a port that is dead already.  */
static void
test_dead (void)
{
  vm_address_t at = big_region ();
  mach_port_t port;
  mach_msg_return_t mr;
  kern_return_t kr;

  port = receive_right ();
  kr = mach_port_insert_right (mach_task_self (), port, port,
			       MACH_MSG_TYPE_MAKE_SEND);
  ASSERT_RET (kr, "mach_port_insert_right");
  kr = mach_port_mod_refs (mach_task_self (), port, MACH_PORT_RIGHT_RECEIVE,
			   -1);
  ASSERT_RET (kr, "mach_port_mod_refs");

  mr = send_piece (port, MACH_MSG_TYPE_COPY_SEND, at, 8, BIG);
  if (mr != MACH_SEND_INVALID_DEST)
    WRONG ("send of 512 MB of bytes to a dead port: %s", e2s (mr));
  else
    printf ("512 MB of bytes, the port dead: refused\n");

  mr = send_piece (port, MACH_MSG_TYPE_COPY_SEND, at, 4096, 1u << 20);
  if (mr != MACH_SEND_INVALID_DEST)
    WRONG ("send of 1 M items of 4096 bits to a dead port: %s", e2s (mr));
  else
    printf ("512 MB in 4096-bit items, the port dead: refused\n");

  kr = mach_port_deallocate (mach_task_self (), port);
  ASSERT_RET (kr, "mach_port_deallocate");
  vm_deallocate (mach_task_self (), at, BIG);
}

/* Receive a piece and check its type and its first and last word.  */
static void
take (mach_port_t port, mach_msg_type_size_t size,
      mach_msg_type_number_t number)
{
  struct piece r;
  mach_msg_return_t mr;

  memset (&r, 0, sizeof r);
  mr = mach_msg (&r.head, MACH_RCV_MSG, 0, sizeof r, port,
		 MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
  if (mr != MACH_MSG_SUCCESS)
    {
      WRONG ("receive of a piece of %u of %u bits: %s",
	     (unsigned) number, (unsigned) size, e2s (mr));
      return;
    }
  if (r.type.msgtl_size != size || r.type.msgtl_number != number
      || r.type.msgtl_header.msgt_longform != TRUE
      || r.type.msgtl_header.msgt_inline != FALSE)
    WRONG ("received type %u of %u bits, wanted %u of %u bits",
	   (unsigned) r.type.msgtl_number, (unsigned) r.type.msgtl_size,
	   (unsigned) number, (unsigned) size);
  else if (r.data == 0
	   || *(volatile int *) r.data != FIRST
	   || *(volatile int *) (r.data + BIG - sizeof (int)) != LAST)
    WRONG ("the words of the piece are not what was sent (data 0x%x)",
	   (unsigned) r.data);
  else
    printf ("%u items of %u bits received\n", (unsigned) number,
	    (unsigned) size);

  if (r.data != 0)
    vm_deallocate (mach_task_self (), (vm_address_t) r.data, BIG);
}

/* A piece sent to a port of ours and received: type, first and last word.  */
static void
test_take (void)
{
  vm_address_t at = big_region ();
  mach_port_t port;
  mach_msg_return_t mr;

  port = receive_right ();
  mr = send_piece (port, MACH_MSG_TYPE_MAKE_SEND, at, 8, BIG);
  if (mr != MACH_MSG_SUCCESS)
    WRONG ("send of 512 MB of bytes: %s", e2s (mr));
  take (port, 8, BIG);

  mr = send_piece (port, MACH_MSG_TYPE_MAKE_SEND, at, 4096, 1u << 20);
  if (mr != MACH_MSG_SUCCESS)
    WRONG ("send of 1 M items of 4096 bits: %s", e2s (mr));
  take (port, 4096, 1u << 20);

  mach_port_destroy (mach_task_self (), port);
  vm_deallocate (mach_task_self (), at, BIG);
}

/* A task which ends with such a message still in the queue of its port.  */
static volatile int *said;	/* a page shared with the parent */

static void
child_main (void *arg)
{
  vm_address_t at = 0;
  mach_port_t port;
  kern_return_t kr;
  mach_msg_return_t mr;

  kr = vm_allocate (mach_task_self (), &at, BIG, TRUE);
  if (kr == KERN_SUCCESS)
    kr = mach_port_allocate (mach_task_self (), MACH_PORT_RIGHT_RECEIVE,
			     &port);
  if (kr != KERN_SUCCESS)
    *said = -1;
  else
    {
      mr = send_piece (port, MACH_MSG_TYPE_MAKE_SEND, at, 8,
		       (mach_msg_type_number_t) BIG);
      *said = (mr == MACH_MSG_SUCCESS) ? 1 : -2;
    }
  for (;;)
    msleep (1000);
}

static void
test_end (void)
{
  vm_address_t page = 0;
  task_t child;
  thread_t thread;
  kern_return_t kr;
  int spins;

  kr = vm_allocate (mach_task_self (), &page, vm_page_size, TRUE);
  ASSERT_RET (kr, "vm_allocate the shared page");
  kr = vm_inherit (mach_task_self (), page, vm_page_size, VM_INHERIT_SHARE);
  ASSERT_RET (kr, "vm_inherit");
  said = (volatile int *) page;
  *said = 0;

  kr = task_create (mach_task_self (), TRUE, &child);
  ASSERT_RET (kr, "task_create");
  thread = test_thread_start (child, child_main, 0);

  for (spins = 0; *said == 0 && spins < 10000; spins++)
    msleep (1);
  if (*said != 1)
    WRONG ("the child did not send the piece (%d)", (int) *said);
  else
    printf ("the piece is in the port of the child task\n");

  kr = task_terminate (child);
  ASSERT_RET (kr, "task_terminate");
  mach_port_destroy (mach_task_self (), child);
  mach_port_deallocate (mach_task_self (), thread);
  printf ("the child task ended with the piece in its port\n");
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  test_read ();
  test_destroy ();
  test_dead ();
  test_take ();
  test_end ();

  ASSERT (!wrong, "a piece of a message");
  return 0;
}
