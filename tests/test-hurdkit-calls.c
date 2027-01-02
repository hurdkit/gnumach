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

/* The calls which only Hurdkit's kernel has are in a list of their own,
   hurdkit.defs.  A number of a call must never change, so this test sends the
   messages itself and does not use the stubs.

   vm_page_read_if_present was in gnumach.defs first.  Programs which were
   built then send the old number: ext2fs uses the call to see what it is
   about to write, and does without if it fails.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/mach_types.h>
#include <mach/message.h>
#include <mach/mig_errors.h>
#include <mach/vm_param.h>

#include <mach.user.h>
#include <mach_port.user.h>

#define FIRST_CALL	500000	/* vm_page_read_if_present */
#define OLD_NUMBER	4217	/* the same call in gnumach.defs */

struct request
{
  mach_msg_header_t head;
  mach_msg_type_t vaddr_type;
  vm_address_t vaddr;
};

struct reply
{
  mach_msg_header_t head;
  mach_msg_type_t ret_type;
  kern_return_t ret;
  mach_msg_type_t page_type;
  vm_page_data_t page;
};

/* Send the request with this number to the kernel, and return what it
   answers.  The page comes back in ANSWER.  */
static kern_return_t
call (int number, vm_address_t vaddr, struct reply *answer)
{
  static union
  {
    struct request in;
    struct reply out;
  } message;
  mach_port_t port = mach_reply_port ();
  mach_msg_return_t err;

  memset (&message, 0, sizeof message);
  message.in.head.msgh_bits = MACH_MSGH_BITS (MACH_MSG_TYPE_COPY_SEND,
					      MACH_MSG_TYPE_MAKE_SEND_ONCE);
  message.in.head.msgh_size = sizeof message.in;
  message.in.head.msgh_remote_port = mach_task_self ();
  message.in.head.msgh_local_port = port;
  message.in.head.msgh_id = number;
  message.in.vaddr_type.msgt_name = sizeof vaddr == 8
				    ? MACH_MSG_TYPE_INTEGER_64
				    : MACH_MSG_TYPE_INTEGER_32;
  message.in.vaddr_type.msgt_size = 8 * sizeof vaddr;
  message.in.vaddr_type.msgt_number = 1;
  message.in.vaddr_type.msgt_inline = TRUE;
  message.in.vaddr = vaddr;

  err = mach_msg (&message.in.head, MACH_SEND_MSG | MACH_RCV_MSG,
		  sizeof message.in, sizeof message.out, port,
		  MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
  ASSERT_RET (err, "mach_msg");
  ASSERT (message.out.head.msgh_id == number + 100,
	  "the answer is not for this call");
  ASSERT_RET (mach_port_mod_refs (mach_task_self (), port,
				  MACH_PORT_RIGHT_RECEIVE, -1),
	      "mach_port_mod_refs");
  *answer = message.out;
  return message.out.ret;
}

static void
check_call (int number, const unsigned char *page)
{
  static struct reply answer;
  kern_return_t err;

  err = call (number, (vm_address_t) page, &answer);
  printf ("call %d for a page in memory: %d\n", number, err);
  ASSERT_RET (err, "the kernel does not have the call at this number");
  ASSERT (memcmp (answer.page, page, vm_page_size) == 0,
	  "the contents of the page are wrong");

  err = call (number, (vm_address_t) page + 1, &answer);
  printf ("call %d for no page: %d\n", number, err);
  ASSERT (err == KERN_INVALID_ARGUMENT, "another call has this number");
}

static void
check_no_call (int number, vm_address_t page)
{
  static struct reply answer;
  kern_return_t err;

  err = call (number, page, &answer);
  printf ("call %d, which does not exist: %d\n", number, err);
  ASSERT (err == MIG_BAD_ID, "something answers a number without a call");
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  vm_address_t page;

  ASSERT_RET (vm_allocate (mach_task_self (), &page, vm_page_size, TRUE),
	      "vm_allocate");
  for (vm_size_t i = 0; i < vm_page_size; i++)
    ((unsigned char *) page)[i] = (unsigned char) (i * 37u + 11u);

  check_call (FIRST_CALL, (unsigned char *) page);
  check_call (OLD_NUMBER, (unsigned char *) page);

  check_no_call (FIRST_CALL - 1, page);
  check_no_call (FIRST_CALL + 99, page);
  return 0;
}
