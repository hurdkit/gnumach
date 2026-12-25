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
 * A wait of many hours must not be over after a moment.  At 100 ticks a
 * second, the milliseconds of 42 950 s times the ticks do not fit in 32 bits.
 */

#include <syscalls.h>
#include <testlib.h>

#include <mach/message.h>
#include <mach/std_types.h>
#include <mach/mach_types.h>

#include <mach.user.h>
#include <mach_port.user.h>
#include <gnumach.user.h>

#ifndef GSYNC_TIMED
# define GSYNC_TIMED       0x04
#endif

#define LONG_MS		42950000
#define SHORT_MS	500
#define WATCH_MS	2000

static mach_port_t silent;
static uint32_t word;
static volatile int receive_over, gsync_over;

static mach_msg_return_t receive(mach_msg_timeout_t ms)
{
  mach_msg_header_t msg;

  return mach_msg(&msg, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof msg,
                  silent, ms, MACH_PORT_NULL);
}

static int wait_on_word(mach_msg_timeout_t ms)
{
  return gsync_wait(mach_task_self(), (vm_offset_t)&word, 0, 0, ms,
                    GSYNC_TIMED);
}

static void receiver(void *arg)
{
  mach_msg_return_t mr = receive(LONG_MS);

  printf("the long receive ended: %s\n", e2s(mr));
  receive_over = 1;
  thread_terminate(mach_thread_self());
  FAILURE("thread_terminate");
}

static void waiter(void *arg)
{
  int err = wait_on_word(LONG_MS);

  printf("the long gsync_wait ended: %s\n", e2s(err));
  gsync_over = 1;
  thread_terminate(mach_thread_self());
  FAILURE("thread_terminate");
}

int main(int argc, char *argv[], int envc, char *envp[])
{
  int err;

  err = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
                           &silent);
  ASSERT_RET(err, "mach_port_allocate");

  /* Short waits end.  */
  ASSERT(receive(SHORT_MS) == MACH_RCV_TIMED_OUT, "a short receive");
  ASSERT(wait_on_word(SHORT_MS) == KERN_TIMEDOUT, "a short gsync_wait");

  test_thread_start(mach_task_self(), receiver, NULL);
  test_thread_start(mach_task_self(), waiter, NULL);
  msleep(WATCH_MS);
  printf("after %d ms: long receive %s, long gsync_wait %s\n", WATCH_MS,
         receive_over ? "over" : "still waiting",
         gsync_over ? "over" : "still waiting");
  ASSERT(!receive_over, "a receive of 42950 s ended within 2 s");
  ASSERT(!gsync_over, "a gsync_wait of 42950 s ended within 2 s");
  return 0;
}
