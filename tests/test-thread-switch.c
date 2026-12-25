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
 * What a call which gives up the processor leaves behind.
 *
 * thread_switch can be asked to wait for a time.  It has to do so also when no
 * other thread wants the processor, which is the case here: the other threads
 * of the test sleep.  And whatever a thread has called to give up the processor
 * or to wait for a time, a timer of that call must not end a later wait of the
 * thread.  If one ends a receive without a timeout, the kernel fails an
 * assertion.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/mach_types.h>
#include <mach/message.h>
#include <mach/thread_switch.h>

#include <mach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

/* How long the calls are to wait at most, and how long after its start a
   thread sends the message for the receive which follows.  */
#define CALL_MS		200
#define MESSAGE_MS	700
/* The clocks which measure and end a wait need not agree to the last tick.  */
#define TOLERANCE_MS	20
#define ROUNDS		3

struct sender
{
  mach_port_t port;
  mach_msg_timeout_t delay;
};

static int failures;

static void check(const char *name, const char *what, bool right)
{
  printf("thread switch, %s, %s: %s\n", name, what, right ? "right" : "WRONG");
  if (!right)
    failures++;
}

static long now_ms(void)
{
  time_value_t now;
  int err = host_get_time(mach_host_self(), &now);
  ASSERT_RET(err, "host_get_time");
  return (long)(now.seconds % 1000000) * 1000 + now.microseconds / 1000;
}

static mach_port_t new_port(void)
{
  mach_port_t port;
  int err = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
                               &port);
  ASSERT_RET(err, "mach_port_allocate");
  return port;
}

static void send_later(void *arg)
{
  struct sender *s = arg;
  mach_msg_header_t message;
  int err;

  msleep(s->delay);
  message.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0);
  message.msgh_size = sizeof message;
  message.msgh_remote_port = s->port;
  message.msgh_local_port = MACH_PORT_NULL;
  message.msgh_id = 1;
  err = mach_msg(&message, MACH_SEND_MSG, sizeof message, 0, MACH_PORT_NULL,
                 MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
  ASSERT_RET(err, "send");
  thread_terminate(mach_thread_self());
  FAILURE("thread_terminate");
}

static int receive(mach_port_t port, mach_msg_option_t option,
                   mach_msg_timeout_t timeout)
{
  struct
  {
    mach_msg_header_t header;
    char space[64];
  } message;

  return mach_msg(&message.header, MACH_RCV_MSG | option, 0, sizeof message,
                  port, timeout, MACH_PORT_NULL);
}

static void call_swtch(void)
{
  swtch();
}

static void call_swtch_pri(void)
{
  swtch_pri(0);
}

static void switch_none(void)
{
  int err = thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0);
  ASSERT_RET(err, "thread_switch");
}

static void switch_depress(void)
{
  int err = thread_switch(MACH_PORT_NULL, SWITCH_OPTION_DEPRESS, CALL_MS);
  ASSERT_RET(err, "thread_switch");
}

static void switch_wait(void)
{
  int err = thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, CALL_MS);
  ASSERT_RET(err, "thread_switch");
}

/* The message comes before the time is over.  */
static void timed_receive(void)
{
  static struct sender s;
  int err;

  s.port = new_port();
  s.delay = CALL_MS / 4;
  test_thread_start(mach_task_self(), send_later, &s);
  err = receive(s.port, MACH_RCV_TIMEOUT, CALL_MS);
  ASSERT(err == MACH_MSG_SUCCESS || err == MACH_RCV_TIMED_OUT,
         "receive with a timeout");
}

/* The call lasts as long as it was asked to.  */
static void waits(void)
{
  bool right = true;

  for (int i = 0; i < ROUNDS; i++) {
    long start = now_ms(), waited;

    switch_wait();
    waited = now_ms() - start;
    printf("thread_switch waited %ld ms of %d\n", waited, CALL_MS);
    if (waited < CALL_MS - TOLERANCE_MS)
      right = false;
    /* This uses the timer of the thread itself.  */
    msleep(2 * CALL_MS);
  }
  check("option wait", "waits", right);
}

/* Nothing but its message ends the wait after the call.  */
static void next_wait(const char *name, void (*call)(void))
{
  static struct sender senders[8];
  static int used;
  struct sender *s = &senders[used++];
  int err;

  ASSERT(used <= 8, "too many calls");
  s->port = new_port();
  s->delay = MESSAGE_MS;
  test_thread_start(mach_task_self(), send_later, s);
  /* Let it go to sleep.  */
  msleep(50);
  call();
  err = receive(s->port, 0, 0);
  check(name, "the next wait goes on until its message", err == MACH_MSG_SUCCESS);
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  waits();
  next_wait("swtch", call_swtch);
  next_wait("swtch_pri", call_swtch_pri);
  next_wait("no option", switch_none);
  next_wait("option depress", switch_depress);
  next_wait("receive with a timeout", timed_receive);
  next_wait("option wait", switch_wait);
  ASSERT(failures == 0, "see above");
  return 0;
}
