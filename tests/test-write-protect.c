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
 * The kernel stores into the memory of its caller, here the message which a
 * thread receives.  That has to respect the protection of the pages on every
 * processor.  Otherwise the message gets into a page which others share until
 * it is written to, or into one which the thread may only read.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/mach_types.h>
#include <mach/message.h>
#include <mach/vm_prot.h>

#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

#define OLD		0x11
#define NEW		0x77
#define TEXT_BYTES	256

struct text_message
{
  mach_msg_header_t header;
  mach_msg_type_t type;
  char text[TEXT_BYTES];
};

static mach_port_t port;
static int failures;

static void check(const char *where, const char *what, bool right)
{
  printf("write protection, %s, %s: %s\n", where, what,
         right ? "right" : "WRONG");
  if (!right)
    failures++;
}

/* Is all of the page old?  This also has the page mapped, for reading.  */
static bool is_old(vm_address_t page)
{
  volatile char *p = (volatile char *)page;

  for (vm_size_t i = 0; i < vm_page_size; i++)
    if (p[i] != OLD)
      return false;
  return true;
}

static vm_address_t old_page(void)
{
  vm_address_t page = 0;
  int err = vm_allocate(mach_task_self(), &page, vm_page_size, TRUE);
  ASSERT_RET(err, "vm_allocate");
  memset((void *)page, OLD, vm_page_size);
  return page;
}

/* Have the kernel store a message at the start of the page.  */
static int receive_into(vm_address_t page)
{
  struct text_message message;
  int err;

  memset(&message, 0, sizeof message);
  message.header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0);
  message.header.msgh_size = sizeof message;
  message.header.msgh_remote_port = port;
  message.header.msgh_local_port = MACH_PORT_NULL;
  message.header.msgh_id = 1;
  message.type.msgt_name = MACH_MSG_TYPE_CHAR;
  message.type.msgt_size = 8;
  message.type.msgt_number = TEXT_BYTES;
  message.type.msgt_inline = TRUE;
  memset(message.text, NEW, sizeof message.text);
  err = mach_msg(&message.header, MACH_SEND_MSG, sizeof message, 0,
                 MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
  ASSERT_RET(err, "send");

  return mach_msg((mach_msg_header_t *)page, MACH_RCV_MSG | MACH_RCV_TIMEOUT,
                  0, vm_page_size, port, 1000, MACH_PORT_NULL);
}

static void copy_on_write(const char *where)
{
  vm_address_t page = old_page();
  vm_offset_t copy;
  mach_msg_type_number_t size;
  int err;

  err = vm_read(mach_task_self(), page, vm_page_size, &copy, &size);
  ASSERT_RET(err, "vm_read");
  ASSERT(is_old(page) && is_old(copy), "copy of a page");

  err = receive_into(page);
  ASSERT_RET(err, "receive");
  ASSERT(((struct text_message *)page)->text[TEXT_BYTES - 1] == NEW,
         "text of the message");
  check(where, "the copy of a page keeps its content", is_old(copy));
}

static void read_only(const char *where)
{
  vm_address_t page = old_page();
  int err;

  err = vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ);
  ASSERT_RET(err, "vm_protect");
  ASSERT(is_old(page), "page to read");

  err = receive_into(page);
  check(where, "a page to read refuses the message",
        err == MACH_RCV_INVALID_DATA);
  check(where, "a page to read keeps its content", is_old(page));
}

/* Where there is another processor, move this thread to it.  All but the first
   one are in a processor set of their own, which also exists without them.  */
static bool use_other_processor(void)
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
  err = task_get_assignment(mach_task_self(), &assigned);
  ASSERT_RET(err, "task_get_assignment");
  err = host_processor_sets(mach_host_self(), &psets, &npsets);
  ASSERT_RET(err, "host_processor_sets");
  for (mach_msg_type_number_t i = 0; i < npsets; i++) {
    if (psets[i] == assigned)
      continue;
    err = host_processor_set_priv(host_priv(), psets[i], &control);
    ASSERT_RET(err, "host_processor_set_priv");
    err = thread_assign(mach_thread_self(), control);
    ASSERT_RET(err, "thread_assign");
    return true;
  }
  return false;
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  int err = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
                               &port);
  ASSERT_RET(err, "mach_port_allocate");

  copy_on_write("first processor");
  read_only("first processor");
  if (use_other_processor()) {
    copy_on_write("another processor");
    read_only("another processor");
  } else
    printf("write protection: there is only one processor\n");
  ASSERT(failures == 0, "see above");
  return 0;
}
