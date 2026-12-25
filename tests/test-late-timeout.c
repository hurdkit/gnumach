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
 * A thread timeout which softclock delivers late must not end a later wait.
 *
 * softclock takes an expired timer off the wheel and calls thread_timeout
 * after dropping the lock, and a thread on another processor can be woken and
 * wait again in between.  The window is a few instructions long, so
 * late-timeout.gdb holds it open, and "make check" does not run this test.  In
 * a build directory configured with --enable-ncpus=2:
 *
 *	make debug-late-timeout				(one terminal)
 *	gdb -batch -x SRCDIR/tests/late-timeout.gdb gnumach	(another)
 *
 * Without the debugger the first wait just times out and the test passes.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/message.h>
#include <mach/mach_types.h>
#include <mach/thread_info.h>
#include <mach.user.h>
#include <gnumach.user.h>
#include <mach_host.user.h>
#include <mach_port.user.h>

#define FIRST_TIMEOUT_MS	3000

/* Set by the debugger once the first wait is about to be ended. */
static volatile int late_go;

static volatile int waiter_stage;
static volatile mach_msg_return_t first_result;
static volatile mach_msg_return_t second_result;
static mach_port_t timed_port, untimed_port, warm_port;
static thread_t waiter_thread;

static void join_second_processor(void)
{
  processor_set_name_array_t psets = 0;
  mach_msg_type_number_t npsets = 0;
  mach_port_t own = MACH_PORT_NULL, control = MACH_PORT_NULL;
  int err;

  err = task_get_assignment(mach_task_self(), &own);
  ASSERT_RET(err, "task_get_assignment");
  err = host_processor_sets(mach_host_self(), &psets, &npsets);
  ASSERT_RET(err, "host_processor_sets");
  for (mach_msg_type_number_t i = 0; i < npsets; i++) {
    if (psets[i] == own)
      continue;
    err = host_processor_set_priv(host_priv(), psets[i], &control);
    ASSERT_RET(err, "host_processor_set_priv");
    err = thread_assign(mach_thread_self(), control);
    ASSERT_RET(err, "thread_assign");
    return;
  }
  FAILURE("no second processor set");
}

static mach_msg_return_t receive(mach_port_t port, mach_msg_timeout_t ms)
{
  struct {
    mach_msg_header_t header;
    char body[64];
  } msg;

  return mach_msg(&msg.header, MACH_RCV_MSG | (ms ? MACH_RCV_TIMEOUT : 0),
                  0, sizeof(msg), port, ms, MACH_PORT_NULL);
}

static void send(mach_port_t port)
{
  mach_msg_header_t msg;
  mach_msg_return_t err;

  msg.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0);
  msg.msgh_size = sizeof(msg);
  msg.msgh_remote_port = port;
  msg.msgh_local_port = MACH_PORT_NULL;
  msg.msgh_id = 1;
  err = mach_msg(&msg, MACH_SEND_MSG, sizeof(msg), 0, MACH_PORT_NULL,
                 MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
  ASSERT_RET(err, "send");
}

static void waiter(void *arg)
{
  (void)arg;
  join_second_processor();
  /* The debugger finds the threads by their names.  They are short because
     the message stubs of the tests pass only 8 bytes of a name.  */
  thread_set_name(mach_thread_self(), "waiter");
  first_result = receive(timed_port, FIRST_TIMEOUT_MS);
  waiter_stage = 1;
  second_result = receive(untimed_port, 0);
  waiter_stage = 2;
  thread_terminate(mach_thread_self());
  FAILURE("thread_terminate");
}

static int waits(thread_t thread)
{
  struct thread_basic_info info;
  mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
  int err = thread_info(thread, THREAD_BASIC_INFO, (thread_info_t)&info,
                        &count);
  ASSERT_RET(err, "thread_info");
  return info.run_state == TH_STATE_WAITING;
}

static void sender(void *arg)
{
  (void)arg;
  join_second_processor();
  /* Have the kernel's caches for a message filled while both processors
     run.  */
  send(warm_port);
  receive(warm_port, 0);

  while (!late_go)
    ;
  send(timed_port);
  while (waiter_stage != 1 || !waits(waiter_thread))
    ;
  /* The debugger stops here and lets the other processor go on.  */
  thread_set_name(mach_thread_self(), "proceed");
  thread_terminate(mach_thread_self());
  FAILURE("thread_terminate");
}

static mach_port_t receive_right(void)
{
  mach_port_t port;
  int err = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
                               &port);
  ASSERT_RET(err, "mach_port_allocate");
  return port;
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  processor_set_name_array_t psets = 0;
  mach_msg_type_number_t npsets = 0;
  int err = host_processor_sets(mach_host_self(), &psets, &npsets);
  ASSERT_RET(err, "host_processor_sets");
  if (npsets < 2) {
    printf("no second processor set, nothing to race with\n");
    return 0;
  }

  timed_port = receive_right();
  untimed_port = receive_right();
  warm_port = receive_right();
  waiter_thread = test_thread_start(mach_task_self(), waiter, 0);
  test_thread_start(mach_task_self(), sender, 0);

  while (waiter_stage == 0)
    msleep(100);
  msleep(1000);
  send(untimed_port);
  for (int i = 0; i < 100 && waiter_stage != 2; i++)
    msleep(100);

  printf("first wait 0x%x, second wait 0x%x, stage %d\n",
         first_result, second_result, waiter_stage);
  ASSERT(waiter_stage == 2, "the waiter did not finish");
  ASSERT(second_result == MACH_MSG_SUCCESS,
         "a wait without a timeout ended without its message");
  return 0;
}
