/*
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
 *  The count of user references of a send right stops at its top: copies
 *  of the right which arrive after that are not counted.  Releasing them
 *  must not count the name away while references to it are still held.
 */

#include <mach/message.h>
#include <mach/mach_types.h>

#include <syscalls.h>
#include <testlib.h>

#include <mach.user.h>
#include <mach_port.user.h>

/* Where the kernel stops counting the references of a send right.  */
#define TOP		65534

/* Copies of a right received in each check: more than are counted.  */
#define RECEIVED	(TOP + 100)

struct right_msg
{
  mach_msg_header_t header;
  mach_msg_type_t type;
  mach_port_name_inlined_t port;
};

/* Send the right PORT, with DISPOSITION, in a message to the port TO.  */
static void
send_right (mach_port_t to, mach_msg_type_name_t disposition, mach_port_t port)
{
  struct right_msg msg;
  int err;

  memset (&msg, 0, sizeof (msg));
  msg.header.msgh_bits = MACH_MSGH_BITS (MACH_MSG_TYPE_MAKE_SEND, 0)
                         | MACH_MSGH_BITS_COMPLEX;
  msg.header.msgh_remote_port = to;
  msg.header.msgh_size = sizeof (msg);
  msg.type.msgt_name = disposition;
  msg.type.msgt_size = 8 * sizeof (mach_port_name_inlined_t);
  msg.type.msgt_number = 1;
  msg.type.msgt_inline = TRUE;
  msg.port.name = port;

  err = mach_msg (&msg.header, MACH_SEND_MSG, sizeof (msg), 0, MACH_PORT_NULL,
                  MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
  ASSERT_RET (err, "sending a right");
}

static mach_port_name_t
receive_right (mach_port_t from)
{
  struct right_msg msg;
  int err;

  memset (&msg, 0, sizeof (msg));
  err = mach_msg (&msg.header, MACH_RCV_MSG, 0, sizeof (msg), from,
                  MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
  ASSERT_RET (err, "receiving a right");
  return (mach_port_name_t) msg.port.name;
}

static mach_port_t
new_port (void)
{
  mach_port_t port;
  int err;

  err = mach_port_allocate (mach_task_self (), MACH_PORT_RIGHT_RECEIVE, &port);
  ASSERT_RET (err, "mach_port_allocate");
  return port;
}

/* A name with a send right only, so that releasing the last reference
   removes it.  The receive right travels in a message to *HOLDER, which
   nobody receives: destroying *HOLDER destroys the port.  */
static mach_port_t
send_only (mach_port_t *holder)
{
  mach_port_t port = new_port ();
  int err;

  err = mach_port_insert_right (mach_task_self (), port, port,
                                MACH_MSG_TYPE_MAKE_SEND);
  ASSERT_RET (err, "mach_port_insert_right");
  *holder = new_port ();
  send_right (*holder, MACH_MSG_TYPE_MOVE_RECEIVE, port);
  return port;
}

static mach_port_urefs_t
refs (mach_port_t name, mach_port_right_t right)
{
  mach_port_urefs_t urefs;
  int err;

  err = mach_port_get_refs (mach_task_self (), name, right, &urefs);
  ASSERT_RET (err, "mach_port_get_refs");
  return urefs;
}

/* Receive COUNT copies of the right PORT and keep every one.  */
static void
receive_copies (mach_port_t inbox, mach_port_t port, int count)
{
  for (int i = 0; i < count; i++)
    {
      send_right (inbox, MACH_MSG_TYPE_COPY_SEND, port);
      ASSERT (receive_right (inbox) == port, "the right came under another name");
    }
}

/* NAME no longer names the right.  The name itself may be in use again at
   once: here, every call of the kernel takes a new reply port.  */
static void
check_gone (mach_port_t name)
{
  mach_port_type_t type = 0;
  int err;

  err = mach_port_type (mach_task_self (), name, &type);
  ASSERT (err == KERN_INVALID_NAME
          || !(type & (MACH_PORT_TYPE_SEND | MACH_PORT_TYPE_DEAD_NAME)),
          "releasing all references did not remove the right");
}

/* What a server does which lets messages wait: it holds one reference of
   its own, receives more copies than are counted, and releases one for
   each copy.  Its own must be left.  */
static void
test_release_each_copy (mach_port_t inbox)
{
  mach_port_t holder, port = send_only (&holder);
  mach_port_type_t type = 0;
  int failed = 0;
  int err;

  receive_copies (inbox, port, RECEIVED);
  ASSERT (refs (port, MACH_PORT_RIGHT_SEND) == TOP, "the count did not stop");

  for (int i = 0; i < RECEIVED; i++)
    {
      err = mach_port_deallocate (mach_task_self (), port);
      if (err != KERN_SUCCESS && failed++ == 0)
        printf ("release %d of %d failed: %s\n", i + 1, RECEIVED, e2s (err));
    }

  err = mach_port_type (mach_task_self (), port, &type);
  ASSERT (err == KERN_SUCCESS && type == MACH_PORT_TYPE_SEND,
          "our own right is gone");
  ASSERT (failed == 0, "releasing a received copy failed");
  printf ("release of each copy: the name stands\n");

  err = mach_port_destroy (mach_task_self (), holder);
  ASSERT_RET (err, "destroying the holder");
}

/* The other ways of giving up one reference leave a topped count too.  */
static void
test_other_releases (mach_port_t inbox)
{
  mach_port_t holder, port = send_only (&holder);
  struct right_msg both;
  int err;

  receive_copies (inbox, port, RECEIVED);

  err = mach_port_mod_refs (mach_task_self (), port, MACH_PORT_RIGHT_SEND, -1);
  ASSERT_RET (err, "mach_port_mod_refs -1");
  ASSERT (refs (port, MACH_PORT_RIGHT_SEND) == TOP, "mod_refs counted down");

  /* Moving one away: looked at before it comes back.  */
  send_right (inbox, MACH_MSG_TYPE_MOVE_SEND, port);
  ASSERT (refs (port, MACH_PORT_RIGHT_SEND) == TOP, "a move counted down");
  ASSERT (receive_right (inbox) == port, "moved right under another name");

  /* Moving two in one message, as destination and reply port.  It waits in
     the port's queue.  */
  memset (&both, 0, sizeof (both));
  both.header.msgh_bits = MACH_MSGH_BITS (MACH_MSG_TYPE_MOVE_SEND,
                                          MACH_MSG_TYPE_MOVE_SEND);
  both.header.msgh_remote_port = port;
  both.header.msgh_local_port = port;
  both.header.msgh_size = sizeof (both.header);
  err = mach_msg (&both.header, MACH_SEND_MSG, sizeof (both.header), 0,
                  MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
  ASSERT_RET (err, "moving two rights");
  ASSERT (refs (port, MACH_PORT_RIGHT_SEND) == TOP, "a double move counted down");
  printf ("other releases: the count stands\n");

  /* Releasing as many as are shown removes the right.  */
  err = mach_port_mod_refs (mach_task_self (), port, MACH_PORT_RIGHT_SEND,
                            -TOP);
  ASSERT_RET (err, "releasing all");
  check_gone (port);

  err = mach_port_destroy (mach_task_self (), holder);
  ASSERT_RET (err, "destroying the holder");
}

/* A dead name has the same count.  */
static void
test_dead_name (mach_port_t inbox)
{
  mach_port_t holder, port = send_only (&holder);
  mach_port_type_t type;
  int err;

  receive_copies (inbox, port, RECEIVED);
  err = mach_port_destroy (mach_task_self (), holder);
  ASSERT_RET (err, "destroying the port");
  err = mach_port_type (mach_task_self (), port, &type);
  ASSERT_RET (err, "mach_port_type");
  ASSERT (type == MACH_PORT_TYPE_DEAD_NAME, "not a dead name");
  ASSERT (refs (port, MACH_PORT_RIGHT_DEAD_NAME) == TOP, "dead name count");

  err = mach_port_deallocate (mach_task_self (), port);
  ASSERT_RET (err, "releasing a dead name");
  err = mach_port_mod_refs (mach_task_self (), port,
                            MACH_PORT_RIGHT_DEAD_NAME, -1);
  ASSERT_RET (err, "mach_port_mod_refs -1 on a dead name");
  send_right (inbox, MACH_MSG_TYPE_MOVE_SEND, port);
  receive_right (inbox);
  ASSERT (refs (port, MACH_PORT_RIGHT_DEAD_NAME) == TOP,
          "a dead name counted down");
  printf ("dead name: the count stands\n");

  err = mach_port_mod_refs (mach_task_self (), port,
                            MACH_PORT_RIGHT_DEAD_NAME, -TOP);
  ASSERT_RET (err, "releasing all of a dead name");
  check_gone (port);
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  mach_port_t inbox = new_port ();

  test_release_each_copy (inbox);
  test_other_releases (inbox);
  test_dead_name (inbox);
  return 0;
}
