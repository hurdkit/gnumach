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
 * A server sends its reply and waits for the next request in one call, with
 * MACH_RCV_LARGE and mostly with a time limit.  The thread which waits for
 * the reply has to go on on the processor of the server, which has nothing
 * more to do, as the server went on on the processor of that thread when it
 * sent the request.  If it is woken on another processor, that costs more
 * than all the rest of a small request.  After such a switch the options
 * still have to do what they are for.
 */

#include <syscalls.h>
#include <testlib.h>

#include <stddef.h>

#include <mach/std_types.h>
#include <mach/mach_types.h>
#include <mach/message.h>
#include <mach/mig_errors.h>

#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

#define ROUNDS 1000
#define LIMIT 1000		/* of the server's wait, in milliseconds */

struct message
{
  mach_msg_header_t header;
  mach_msg_type_t type;
  union
  {
    char data[1024];
    mach_port_name_inlined_t port;
  };
};

#define SMALL (offsetof (struct message, data) + 64)
#define LARGE (sizeof (struct message))

/* What a request asks for.  */
enum { ECHO = 100, PORT };

struct server
{
  const char *name;
  mach_port_t port;		/* takes the requests */
  mach_port_t receives;		/* this port, or a set with it */
  thread_t thread;

  /* For the wait after a reply.  */
  volatile mach_msg_option_t option;
  volatile mach_msg_timeout_t limit;
};

/* How a wait without a request ended.  */
struct end
{
  mach_msg_header_t header;
  mach_msg_type_t type;
  uint32_t result;
  uint32_t when;		/* uptime in microseconds */
  uint32_t size;		/* of the request, if there is no room */
};

static mach_port_t reply_port;
static mach_port_t news;	/* tells how a wait without a request ended */
static int wrong;

/* The number of this processor's local APIC.  */
static int
this_processor (void)
{
  unsigned int a = 1, b, c = 0, d;

  asm volatile ("cpuid" : "+a" (a), "=b" (b), "+c" (c), "=d" (d));
  return b >> 24;
}

/* In microseconds.  It wraps around, which does not matter for a difference.  */
static uint32_t
uptime (void)
{
  time_value64_t t;

  ASSERT_RET (host_get_uptime64 (mach_host_self (), &t), "host_get_uptime64");
  return (uint32_t) t.seconds * 1000000 + (uint32_t) t.nanoseconds / 1000;
}

static mach_port_t
new_port (mach_port_right_t kind)
{
  mach_port_t port;

  ASSERT_RET (mach_port_allocate (mach_task_self (), kind, &port),
	      "mach_port_allocate");
  return port;
}

/* Tell the main thread that a wait ended with RESULT.  */
static void
tell (mach_msg_return_t result, mach_msg_size_t size)
{
  struct end end;

  memset (&end, 0, sizeof end);
  end.header.msgh_bits = MACH_MSGH_BITS (MACH_MSG_TYPE_MAKE_SEND, 0);
  end.header.msgh_size = sizeof end;
  end.header.msgh_remote_port = news;
  end.type.msgt_name = MACH_MSG_TYPE_INTEGER_32;
  end.type.msgt_size = 32;
  end.type.msgt_number = 3;
  end.type.msgt_inline = TRUE;
  end.result = result;
  end.when = uptime ();
  end.size = size;
  ASSERT_RET (mach_msg (&end.header, MACH_SEND_MSG, sizeof end, 0,
			MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL),
	      "tell");
}

static struct end
expect (mach_msg_return_t result, const char *what)
{
  struct end end;

  ASSERT_RET (mach_msg (&end.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
			sizeof end, news, 20 * LIMIT, MACH_PORT_NULL),
	      what);
  if (end.result != result)
    printf ("the wait ended with 0x%x\n", end.result);
  ASSERT (end.result == result, what);
  return end;
}

static void
serve (void *arg)
{
  struct server *s = arg;
  struct message msg;
  mach_msg_option_t send = 0;
  mach_msg_size_t room = SMALL;
  mach_msg_return_t result;

  for (;;)
    {
      /* Once a wait has ended without a request, the next one has no time
	 limit.  */
      result = mach_msg (&msg.header,
			 MACH_RCV_MSG | MACH_RCV_LARGE
			 | (send ? send | s->option : 0),
			 send ? msg.header.msgh_size : 0, room, s->receives,
			 send ? s->limit : MACH_MSG_TIMEOUT_NONE,
			 MACH_PORT_NULL);
      room = SMALL;
      if (result != MACH_MSG_SUCCESS)
	{
	  if (result == MACH_RCV_TOO_LARGE)
	    room = LARGE;
	  send = 0;
	  tell (result, msg.header.msgh_size);
	  continue;
	}

      /* The port for the reply is where it has to be.  */
      msg.header.msgh_bits = MACH_MSGH_BITS (MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
      msg.header.msgh_local_port = MACH_PORT_NULL;
      if (msg.header.msgh_id == PORT)
	{
	  msg.header.msgh_bits |= MACH_MSGH_BITS_COMPLEX;
	  msg.header.msgh_size = offsetof (struct message, data)
				 + sizeof msg.port;
	  msg.type.msgt_name = MACH_MSG_TYPE_MAKE_SEND;
	  msg.type.msgt_size = 8 * sizeof msg.port;
	  msg.type.msgt_number = 1;
	  msg.port.name = s->port;
	}
      send = MACH_SEND_MSG;
      msg.header.msgh_id = this_processor ();
    }
}

/* Send a request.  Return whether the reply came to the processor from which
   the server sent it.  */
static int
call (struct server *s, int what, mach_msg_size_t size)
{
  struct message msg;
  const int count = size - offsetof (struct message, data);
  int here, i;

  memset (&msg, 0, sizeof msg);
  msg.header.msgh_bits = MACH_MSGH_BITS (MACH_MSG_TYPE_COPY_SEND,
					 MACH_MSG_TYPE_MAKE_SEND_ONCE);
  msg.header.msgh_size = size;
  msg.header.msgh_remote_port = s->port;
  msg.header.msgh_local_port = reply_port;
  msg.header.msgh_id = what;
  msg.type.msgt_name = MACH_MSG_TYPE_CHAR;
  msg.type.msgt_size = 8;
  msg.type.msgt_number = count;
  msg.type.msgt_inline = TRUE;
  for (i = 0; i < count; i++)
    msg.data[i] = i;

  ASSERT_RET (mach_msg (&msg.header, MACH_SEND_MSG | MACH_RCV_MSG, size,
			sizeof msg, reply_port, MACH_MSG_TIMEOUT_NONE,
			MACH_PORT_NULL),
	      "request");
  here = this_processor ();

  if (what == PORT)
    {
      ASSERT (msg.port.name == s->port, "the reply has another port");
      ASSERT_RET (mach_port_mod_refs (mach_task_self (), s->port,
				      MACH_PORT_RIGHT_SEND, -1),
		  "mach_port_mod_refs");
    }
  else
    {
      ASSERT (msg.header.msgh_size == size, "the reply has another size");
      for (i = 0; i < count; i++)
	ASSERT (msg.data[i] == (char) i, "the reply has other data");
    }
  return msg.header.msgh_id == here;
}

static void
processors (struct server *s, int what, const char *kind)
{
  int i, same = 0;

  for (i = 0; i < ROUNDS; i++)
    same += call (s, what, SMALL);
  printf ("server on a %s, %s: %d of %d replies came to its processor\n",
	  s->name, kind, same, ROUNDS);
  /* Now and then the processor has something else to do.  */
  if (same <= ROUNDS / 2)
    wrong++;
}

/* From now on the server waits so long after each reply.  */
static void
set_limit (struct server *s, mach_msg_timeout_t limit)
{
  s->limit = limit;
  s->option = MACH_RCV_TIMEOUT;
}

static void
no_limit (struct server *s)
{
  s->option = 0;
  s->limit = MACH_MSG_TIMEOUT_NONE;
}

/* The server waits for LIMIT after its last reply, neither more nor less.  */
static void
time_limit (struct server *s, int requests)
{
  uint32_t start = 0;
  int32_t passed;
  int i;

  set_limit (s, LIMIT);
  for (i = 0; i < requests; i++)
    {
      if (i > 0)
	msleep (LIMIT / 4);
      start = uptime ();
      call (s, ECHO, SMALL);
    }
  /* A slow machine may have given it the time to give up before the last
     request as well.  */
  do
    passed = expect (MACH_RCV_TIMED_OUT, "a wait with a time limit").when
	     - start;
  while (passed < 0);
  no_limit (s);
  printf ("server on a %s: gave up %d ms after request %d\n",
	  s->name, passed / 1000, requests);
  ASSERT (passed >= LIMIT * 1000, "the wait ended before its time");
}

static void
test (struct server *s)
{
  s->thread = test_thread_start (mach_task_self (), serve, s);

  processors (s, ECHO, "no limit");
  processors (s, PORT, "no limit, a port in the reply");
  set_limit (s, 1000 * LIMIT);
  processors (s, ECHO, "time limit");
  processors (s, PORT, "time limit, a port in the reply");

  time_limit (s, 1);
  time_limit (s, 3);

  /* It looks for a request, but does not wait.  */
  set_limit (s, 0);
  call (s, ECHO, SMALL);
  expect (MACH_RCV_TIMED_OUT, "a look for the next request");
  no_limit (s);

  /* It learns the size of a request for which it has no room, and gets the
     request afterwards.  */
  call (s, ECHO, SMALL);
  call (s, ECHO, LARGE);
  ASSERT (expect (MACH_RCV_TOO_LARGE, "a large request").size >= LARGE,
	  "the size of a large request");

  call (s, ECHO, SMALL);
  ASSERT_RET (thread_suspend (s->thread), "thread_suspend");
  ASSERT_RET (thread_abort (s->thread), "thread_abort");
  ASSERT_RET (thread_resume (s->thread), "thread_resume");
  expect (MACH_RCV_INTERRUPTED, "a wait which was interrupted");
  call (s, ECHO, SMALL);
}

/* The kernel is a server as well.  It has no such call and says so.  */
static void
ask_kernel (void)
{
  struct message msg;

  memset (&msg, 0, sizeof msg);
  msg.header.msgh_bits = MACH_MSGH_BITS (MACH_MSG_TYPE_COPY_SEND,
					 MACH_MSG_TYPE_MAKE_SEND_ONCE);
  msg.header.msgh_size = sizeof msg.header;
  msg.header.msgh_remote_port = mach_host_self ();
  msg.header.msgh_local_port = reply_port;
  msg.header.msgh_id = 1;
  ASSERT_RET (mach_msg (&msg.header,
			MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT
			| MACH_RCV_LARGE,
			sizeof msg.header, sizeof msg, reply_port, 20 * LIMIT,
			MACH_PORT_NULL),
	      "a request to the kernel");
  ASSERT (((mig_reply_header_t *) &msg)->RetCode == MIG_BAD_ID,
	  "the reply of the kernel");
}

int
main (int argc, char *argv[], int envc, char *envp[])
{
  static struct server servers[2] = { { "port" }, { "port set" } };
  int i;

  reply_port = new_port (MACH_PORT_RIGHT_RECEIVE);
  news = new_port (MACH_PORT_RIGHT_RECEIVE);

  for (i = 0; i < 2; i++)
    {
      struct server *s = &servers[i];

      s->port = s->receives = new_port (MACH_PORT_RIGHT_RECEIVE);
      ASSERT_RET (mach_port_insert_right (mach_task_self (), s->port, s->port,
					  MACH_MSG_TYPE_MAKE_SEND),
		  "mach_port_insert_right");
      if (i == 1)
	{
	  s->receives = new_port (MACH_PORT_RIGHT_PORT_SET);
	  ASSERT_RET (mach_port_move_member (mach_task_self (), s->port,
					     s->receives),
		      "mach_port_move_member");
	}
      test (s);
    }
  ask_kernel ();

  ASSERT (wrong == 0, "replies wake another processor");
  return 0;
}
