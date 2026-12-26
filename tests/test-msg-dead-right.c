/*
 *  Copyright (C) 2026 Free Software Foundation
 *
 * This program is free software ; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY ; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with the program ; if not, write to the Free Software
 * Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
 */

/*
 * A right in the body of a message whose port dies while the message is
 * queued is received as MACH_PORT_DEAD, inline and out of line, wherever it
 * stands among live rights; the other rights are received as usual, and the
 * dead port is freed.  A server releases every name it is given: one which
 * is given another right's name in a dead right's place releases that right
 * once too often.
 */

#include <mach/message.h>
#include <mach/mach_types.h>

#include <syscalls.h>
#include <testlib.h>

#include <mach.user.h>
#include <mach_port.user.h>

#define COUNT 4

static mach_port_t queue;
static int wrong;

#define CHECK(cond, what) do {                                          \
    if (!(cond))                                                        \
      {                                                                 \
        printf ("WRONG: %s (port %d)\n", (what), i);                    \
        wrong++;                                                        \
      }                                                                 \
  } while (0)

static mach_port_t
receive_right (void)
{
  mach_port_t port;
  int err;

  err = mach_port_allocate (mach_task_self (), MACH_PORT_RIGHT_RECEIVE, &port);
  ASSERT_RET (err, "mach_port_allocate");
  return port;
}

static mach_port_t
send_right (void)
{
  mach_port_t port = receive_right ();
  int err;

  err = mach_port_insert_right (mach_task_self (), port, port,
                                MACH_MSG_TYPE_MAKE_SEND);
  ASSERT_RET (err, "mach_port_insert_right");
  return port;
}

static void
destroy (mach_port_t port)
{
  int err = mach_port_destroy (mach_task_self (), port);
  ASSERT_RET (err, "mach_port_destroy");
}

/* Send the COUNT rights NAMES of kind TYPE to the queue, let the ports die
   whose bit is set in DEAD, and receive the message: the names which arrive
   are stored in GOT.  */
static void
transfer (mach_msg_type_name_t type, boolean_t inlined,
          const mach_port_name_t *names, unsigned dead, int count,
          mach_port_name_t *got)
{
  union
  {
    struct
    {
      mach_msg_header_t header;
      mach_msg_type_t type;
      mach_port_name_inlined_t ports[COUNT];
    } in;
    struct
    {
      mach_msg_header_t header;
      mach_msg_type_t type;
      mach_port_name_t *array;
    } out;
  } msg;
  mach_msg_size_t size;
  int i, err;

  memset (&msg, 0, sizeof (msg));
  msg.in.type.msgt_name = type;
  msg.in.type.msgt_number = count;
  msg.in.type.msgt_inline = inlined;
  if (inlined)
    {
      msg.in.type.msgt_size = 8 * sizeof (mach_port_name_inlined_t);
      for (i = 0; i < count; i++)
        msg.in.ports[i].name = names[i];
      size = sizeof (msg.in.header) + sizeof (msg.in.type)
             + count * sizeof (mach_port_name_inlined_t);
    }
  else
    {
      msg.out.type.msgt_size = 8 * sizeof (mach_port_t);
      msg.out.array = (mach_port_name_t *) names;
      size = sizeof (msg.out);
    }
  msg.in.header.msgh_bits = MACH_MSGH_BITS (MACH_MSG_TYPE_MAKE_SEND, 0)
                            | MACH_MSGH_BITS_COMPLEX;
  msg.in.header.msgh_remote_port = queue;
  msg.in.header.msgh_local_port = MACH_PORT_NULL;
  msg.in.header.msgh_id = 4321;
  msg.in.header.msgh_size = size;
  err = mach_msg (&msg.in.header, MACH_SEND_MSG, size, 0, MACH_PORT_NULL,
                  MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
  ASSERT_RET (err, "send");

  /* The message now holds the only other reference to these ports.  */
  for (i = 0; i < count; i++)
    if (dead & (1U << i))
      destroy (names[i]);

  err = mach_msg (&msg.in.header, MACH_RCV_MSG, 0, sizeof (msg), queue,
                  MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
  ASSERT_RET (err, "receive");
  ASSERT (msg.in.type.msgt_number == count, "count changed");

  if (inlined)
    for (i = 0; i < count; i++)
      got[i] = msg.in.ports[i].name;
  else
    {
      memcpy (got, msg.out.array, count * sizeof (*got));
      err = vm_deallocate (mach_task_self (),
                           (vm_address_t) msg.out.array,
                           count * sizeof (mach_port_name_t));
      ASSERT_RET (err, "vm_deallocate");
    }
}

/* Send rights: a live one keeps its name and gains one reference.  */
static void
test_send (boolean_t inlined, unsigned dead)
{
  mach_port_name_t names[COUNT], got[COUNT];
  int i, err;

  for (i = 0; i < COUNT; i++)
    names[i] = send_right ();
  transfer (MACH_MSG_TYPE_COPY_SEND, inlined, names, dead, COUNT, got);

  for (i = 0; i < COUNT; i++)
    {
      mach_port_urefs_t refs = 0;

      if (dead & (1U << i))
        {
          CHECK (got[i] == MACH_PORT_NAME_DEAD,
                 "a dead send right arrives under another name");
          continue;
        }
      CHECK (got[i] == names[i], "a live send right has another name");
      err = mach_port_get_refs (mach_task_self (), names[i],
                                MACH_PORT_RIGHT_SEND, &refs);
      CHECK (!err && refs == 2, "a live send right was not counted");
      if (!err && refs == 2)
        {
          err = mach_port_deallocate (mach_task_self (), names[i]);
          ASSERT_RET (err, "mach_port_deallocate");
        }
      destroy (names[i]);
    }
}

/* Send-once rights: each live one arrives under a name of its own.  */
static void
test_send_once (boolean_t inlined, unsigned dead)
{
  mach_port_name_t names[COUNT], got[COUNT];
  int i, j, err;

  for (i = 0; i < COUNT; i++)
    names[i] = receive_right ();
  transfer (MACH_MSG_TYPE_MAKE_SEND_ONCE, inlined, names, dead, COUNT, got);

  for (i = 0; i < COUNT; i++)
    {
      mach_port_type_t type = 0;

      if (dead & (1U << i))
        {
          CHECK (got[i] == MACH_PORT_NAME_DEAD,
                 "a dead send-once right arrives under another name");
          continue;
        }
      for (j = 0; j < i; j++)
        CHECK (got[i] != got[j], "two send-once rights under one name");
      err = mach_port_type (mach_task_self (), got[i], &type);
      CHECK (!err && type == MACH_PORT_TYPE_SEND_ONCE,
             "no send-once right has arrived");
      if (!err && type == MACH_PORT_TYPE_SEND_ONCE)
        {
          err = mach_port_deallocate (mach_task_self (), got[i]);
          ASSERT_RET (err, "mach_port_deallocate");
        }
      destroy (names[i]);
    }
}

/* Receive rights cannot die on their way; they arrive as before.  */
static void
test_receive (boolean_t inlined)
{
  mach_port_name_t names[COUNT], got[COUNT];
  int i;

  for (i = 0; i < COUNT; i++)
    names[i] = receive_right ();
  transfer (MACH_MSG_TYPE_MOVE_RECEIVE, inlined, names, 0, COUNT, got);

  for (i = 0; i < COUNT; i++)
    {
      mach_port_type_t type = 0;
      int err = mach_port_type (mach_task_self (), got[i], &type);

      CHECK (!err && type == MACH_PORT_TYPE_RECEIVE,
             "no receive right has arrived");
      if (!err && type == MACH_PORT_TYPE_RECEIVE)
        destroy (got[i]);
    }
}

/* The reference which the message held must go with the dead right: the
   dead port is then freed.  Only the dead right is sent, so that nothing
   is released by a name which might be wrong.  */
#define ROUNDS 2000

static void
test_freed (boolean_t inlined)
{
  long before, left;
  int i;

  before = unnamed_ports ();
  for (i = 0; i < ROUNDS; i++)
    {
      mach_port_name_t name = send_right (), got;

      transfer (MACH_MSG_TYPE_COPY_SEND, inlined, &name, 1, 1, &got);
    }
  left = unnamed_ports () - before;
  printf ("%d dead rights received, %d ports left behind\n",
          ROUNDS, (int) left);
  if (left > ROUNDS / 10)
    {
      printf ("WRONG: dead ports are not freed\n");
      wrong++;
    }
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  /* Which of the four ports die: one in the middle, the first, the last,
     two of them, three, all, none.  */
  static const unsigned deaths[] = { 0x2, 0x1, 0x8, 0x5, 0xb, 0xf, 0x0 };
  unsigned k;
  int inlined;

  queue = send_right ();
  for (inlined = 0; inlined <= 1; inlined++)
    {
      printf ("%s\n", inlined ? "inline" : "out of line");
      test_freed (inlined);
      for (k = 0; k < sizeof (deaths) / sizeof (deaths[0]); k++)
        {
          printf (" dead 0x%x\n", deaths[k]);
          test_send (inlined, deaths[k]);
          test_send_once (inlined, deaths[k]);
        }
      test_receive (inlined);
    }

  ASSERT (!wrong, "rights of dead ports in a message body");
  return 0;
}
