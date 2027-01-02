/*
 *  Copyright (C) 2026 Free Software Foundation, Inc.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA 02111-1307, USA.
 */

/* When memory is so short that whoever needs some has to wait, the kernel does
   not rely on the pager of a memory object to store a changed page soon.  It
   sends the page to the default memory manager as well.  By then the pager can
   have received it on another processor, and can even be done with it.

   Here the test is both of them.  The pager keeps the pages until memory is
   that short.  From then on it gives back every page as soon as it has it, and
   memory is made short again and again.  */

#include <syscalls.h>
#include <testlib.h>

#include <mach/machine/vm_param.h>
#include <mach/mach_types.h>
#include <mach/memory_object.h>
#include <mach/message.h>
#include <mach/mig_errors.h>
#include <mach/vm_statistics.h>
#include <mach/vm_wire.h>

#include <gnumach.user.h>
#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

#define OBJECT_INIT		2200
#define OBJECT_TERMINATE	2201
#define OBJECT_DATA_REQUEST	2203
#define OBJECT_DATA_RETURN	2208
#define OBJECT_CREATE		2250
#define OBJECT_DATA_INITIALIZE	2251

#define PORT_DESTROY		3205
#define PORT_MOVE_MEMBER	3213

#define SECONDS	10

/* So many pages of memory are used.  An emulated machine would need minutes
   for all it has.  */
#define PAGES	32768

#define KERNEL_CALL(call) do {                  \
    kern_return_t kr_ = (call);                 \
    ASSERT_RET (kr_, #call);                    \
  } while (0)

/* Return the data of the next item of a message, or the address of the data if
   it is not in the message, and step past it.  */
static void *
next_item (char **cursor)
{
  mach_msg_type_long_t *type = (mach_msg_type_long_t *) *cursor;
  boolean_t long_form = type->msgtl_header.msgt_longform;
  char *data = *cursor + (long_form ? sizeof *type : sizeof type->msgtl_header);
  vm_size_t bytes = long_form ? type->msgtl_size * type->msgtl_number
    : type->msgtl_header.msgt_size * type->msgtl_header.msgt_number;

  bytes = type->msgtl_header.msgt_inline ? (bytes + 7) / 8 : sizeof (void *);
  *cursor = data + ((bytes + sizeof (uintptr_t) - 1)
                    & ~(sizeof (uintptr_t) - 1));
  return data;
}

static mach_port_t object, manager;

/* Both tasks have this.  */
static struct
{
  /* How many pages the pager was given, and how many the manager as well.  */
  volatile unsigned int returned, twice;
} *counts;

/* Give back a page that came with a message.  This is a trap: it needs no port
   for a reply.  */
static void
give_back (vm_offset_t data)
{
  KERNEL_CALL (syscall_vm_deallocate (mach_task_self (), data, vm_page_size));
}

/* Be the pager of an object which is empty at first, and forget what the
   kernel gives back.  */
static void
be_pager (void *arg)
{
  static vm_offset_t kept[4096];
  unsigned int number_kept = 0, seen = 0, at_once = 0;
  union
  {
    mach_msg_header_t header;
    char space[256];
  } message;
  mach_port_t control;
  vm_offset_t offset, data;
  char *cursor;

  /* Whoever takes the pages must not wait for memory.  */
  KERNEL_CALL (thread_wire (host_priv (), mach_thread_self (), TRUE));

  for (;;)
    {
      KERNEL_CALL (mach_msg (&message.header, MACH_RCV_MSG, 0, sizeof message,
                             object, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
      cursor = message.space + sizeof message.header;
      control = *(mach_port_t *) next_item (&cursor);
      switch (message.header.msgh_id)
        {
        case OBJECT_INIT:
          KERNEL_CALL (memory_object_ready (control, FALSE,
                                            MEMORY_OBJECT_COPY_NONE));
          break;
        case OBJECT_DATA_REQUEST:
          offset = *(vm_offset_t *) next_item (&cursor);
          KERNEL_CALL (memory_object_data_unavailable (control, offset,
                                                       vm_page_size));
          break;
        case OBJECT_DATA_RETURN:
          next_item (&cursor);
          data = *(vm_offset_t *) next_item (&cursor);
          if (at_once > 0)
            {
              give_back (data);
              at_once--;
            }
          else if (number_kept < sizeof kept / sizeof *kept)
            kept[number_kept++] = data;
          else
            give_back (data);
          counts->returned++;

          /* Once the manager is given pages as well, give back at once what
             comes next.  When it has not got any for a while, memory is not
             short any more, so keep the pages again.  */
          if (counts->twice != seen)
            {
              seen = counts->twice;
              at_once = 100;
              while (number_kept > 0)
                give_back (kept[--number_kept]);
            }
          break;
        }
    }
}

/* Call mach_port_destroy or mach_port_move_member.  Their stubs in this library
   use a new port for each reply and never free it.  That is too much memory for
   as many calls as the manager makes.  */
static void
port_call (mach_msg_id_t id, mach_port_t name, mach_port_t after)
{
  static mach_port_t reply = MACH_PORT_NULL;
  struct
  {
    mach_msg_header_t header;
    struct
    {
      mach_msg_type_t type;
      mach_port_name_t name;
    } port[2];
  } request = { { 0 } };
  union
  {
    mig_reply_header_t reply;
    char space[256];
  } answer;
  unsigned int i, number = id == PORT_MOVE_MEMBER ? 2 : 1;

  if (reply == MACH_PORT_NULL)
    reply = mach_reply_port ();

  request.header.msgh_bits = MACH_MSGH_BITS (MACH_MSG_TYPE_COPY_SEND,
                                             MACH_MSG_TYPE_MAKE_SEND_ONCE);
  request.header.msgh_size = sizeof request.header
    + number * sizeof request.port[0];
  request.header.msgh_remote_port = mach_task_self ();
  request.header.msgh_local_port = reply;
  request.header.msgh_id = id;
  for (i = 0; i < number; i++)
    {
      request.port[i].type.msgt_name = MACH_MSG_TYPE_PORT_NAME;
      request.port[i].type.msgt_size = 32;
      request.port[i].type.msgt_number = 1;
      request.port[i].type.msgt_inline = TRUE;
      request.port[i].name = i == 0 ? name : after;
    }

  KERNEL_CALL (mach_msg (&request.header, MACH_SEND_MSG,
                         request.header.msgh_size, 0, MACH_PORT_NULL,
                         MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
  KERNEL_CALL (mach_msg (&answer.reply.Head, MACH_RCV_MSG, 0, sizeof answer,
                         reply, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
  KERNEL_CALL (answer.reply.RetCode);
}

/* Be the default memory manager, with a task of its own, and forget every page
   as well.  The kernel makes a new object, with the size of a page, for each
   page that it sends twice.  */
static void
be_manager (void *arg)
{
  static mach_port_t ended[64][3];
  mach_port_t self = mach_task_self (), objects, port;
  union
  {
    mach_msg_header_t header;
    char space[256];
  } message;
  vm_offset_t offset;
  unsigned int i, next = 0;
  char *cursor;

  KERNEL_CALL (thread_wire (host_priv (), mach_thread_self (), TRUE));
  KERNEL_CALL (mach_port_allocate (self, MACH_PORT_RIGHT_PORT_SET, &objects));
  KERNEL_CALL (mach_port_move_member (self, manager, objects));

  for (;;)
    {
      KERNEL_CALL (mach_msg (&message.header, MACH_RCV_MSG, 0, sizeof message,
                             objects, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL));
      cursor = message.space + sizeof message.header;
      /* The port of a new object, or the control port of one.  */
      port = *(mach_port_t *) next_item (&cursor);
      switch (message.header.msgh_id)
        {
        case OBJECT_CREATE:
          port_call (PORT_MOVE_MEMBER, port, objects);
          counts->twice += *(vm_size_t *) next_item (&cursor) == vm_page_size;
          break;
        case OBJECT_DATA_REQUEST:
          /* The kernel does not know for each page of a large object whether
             we have it.  */
          offset = *(vm_offset_t *) next_item (&cursor);
          KERNEL_CALL (memory_object_data_unavailable (port, offset,
                                                       vm_page_size));
          break;
        case OBJECT_DATA_INITIALIZE:
        case OBJECT_DATA_RETURN:
          next_item (&cursor);
          give_back (*(vm_offset_t *) next_item (&cursor));
          break;
        case OBJECT_TERMINATE:
          /* The kernel can still be using the ports of this object.  Destroy
             those of an earlier one.  */
          for (i = 0; i < 3; i++)
            if (ended[next][i] != MACH_PORT_NULL)
              port_call (PORT_DESTROY, ended[next][i], MACH_PORT_NULL);
          ended[next][0] = message.header.msgh_local_port;
          ended[next][1] = port;
          ended[next][2] = *(mach_port_t *) next_item (&cursor);
          next = (next + 1) % (sizeof ended / sizeof *ended);
          break;
        }
    }
}

/* Has it gone on for long enough since memory got so short for the first
   time?  */
static bool
done (void)
{
  static uint64_t end;
  time_value64_t now;

  if (counts->twice == 0)
    return false;
  KERNEL_CALL (host_get_uptime64 (host_priv (), &now));
  if (end == 0)
    end = now.seconds + SECONDS;
  return now.seconds >= end;
}

/* Write to so many PAGES from ADDRESS on, or until it is done: an emulated
   machine can need much longer than that for all of them.  */
static void
write_pages (vm_address_t address, vm_size_t pages, unsigned int value)
{
  vm_size_t i;

  for (i = 0; i < pages && (i % 256 != 0 || !done ()); i++)
    *(volatile unsigned int *) (address + i * vm_page_size) = value;
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  mach_port_t self = mach_task_self (), registered;
  vm_statistics_data_t stats;
  vm_address_t region = 0, taken;
  vm_size_t pages, more;
  unsigned int round;
  task_t other;

  KERNEL_CALL (vm_allocate (self, (vm_address_t *) &counts, vm_page_size, TRUE));
  KERNEL_CALL (vm_inherit (self, (vm_address_t) counts, vm_page_size,
                           VM_INHERIT_SHARE));
  counts->returned = counts->twice = 0;

  KERNEL_CALL (mach_port_allocate (self, MACH_PORT_RIGHT_RECEIVE, &manager));
  registered = manager;
  KERNEL_CALL (vm_set_default_memory_manager (host_priv (), &registered));

  /* The kernel does not send a page twice if both its pager and the default
     memory manager are in one task.  So the manager is in a copy of this one,
     where the ports it needs have the same names as here.  */
  KERNEL_CALL (task_create (self, TRUE, &other));
  KERNEL_CALL (mach_port_insert_right (other, host_priv (), host_priv (),
                                       MACH_MSG_TYPE_COPY_SEND));
  KERNEL_CALL (mach_port_insert_right (other, manager, manager,
                                       MACH_MSG_TYPE_MOVE_RECEIVE));
  test_thread_start (other, be_manager, 0);
  KERNEL_CALL (vm_wire_all (host_priv (), other, VM_WIRE_CURRENT));

  KERNEL_CALL (mach_port_allocate (self, MACH_PORT_RIGHT_RECEIVE, &object));
  KERNEL_CALL (mach_port_insert_right (self, object, object,
                                       MACH_MSG_TYPE_MAKE_SEND));
  test_thread_start (self, be_pager, 0);
  KERNEL_CALL (vm_wire_all (host_priv (), self, VM_WIRE_CURRENT));

  /* Take away what is not needed.  */
  KERNEL_CALL (vm_statistics (self, &stats));
  if (stats.free_count > PAGES)
    {
      more = stats.free_count - PAGES;
      KERNEL_CALL (vm_allocate (self, &taken, more * vm_page_size, TRUE));
      KERNEL_CALL (vm_wire (host_priv (), self, taken, more * vm_page_size,
                            VM_PROT_READ | VM_PROT_WRITE));
    }

  /* Half of the rest is for the object.  In each round the object is written
     to, and then the other half is used and half as much as the object has.
     Whoever does that has to wait for pages of the object, which have not
     been used for the longest time.  */
  KERNEL_CALL (vm_statistics (self, &stats));
  pages = stats.free_count / 2;
  more = pages + pages / 2;
  KERNEL_CALL (vm_map (self, &region, pages * vm_page_size, 0, TRUE, object, 0,
                       FALSE, VM_PROT_READ | VM_PROT_WRITE,
                       VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE));

  for (round = 0; round < 100 && !done (); round++)
    {
      write_pages (region, pages, round);
      KERNEL_CALL (vm_allocate (self, &taken, more * vm_page_size, TRUE));
      write_pages (taken, more, round);
      KERNEL_CALL (vm_deallocate (self, taken, more * vm_page_size));
    }

  printf ("%u pages were given to the pager, %u of them to the default memory "
          "manager as well\n", counts->returned, counts->twice);
  ASSERT (counts->twice > 0, "memory never got short");
  return 0;
}
